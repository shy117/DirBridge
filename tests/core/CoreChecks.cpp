#include "config/SettingsStore.h"
#include "config/SiteProfile.h"
#include "config/SiteStore.h"
#include "config/PasswordCrypto.h"
#include "config/UserSettings.h"
#include "core/ExternalEditDocument.h"
#include "core/FakeRemoteFileSystem.h"
#include "core/FileCache.h"
#include "core/FileReplacement.h"
#include "core/TransferJob.h"
#include "core/TransferManager.h"
#include "core/TransferQueue.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace
{
void require(bool condition, const std::string &message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

bool containsPath(const std::vector<FileItem> &items, const std::string &path, FileItemType type)
{
    for (const FileItem &item : items)
    {
        if (item.path == path && item.type == type)
        {
            return true;
        }
    }
    return false;
}

std::string permissionsForPath(const std::vector<FileItem> &items, const std::string &path)
{
    for (const FileItem &item : items)
    {
        if (item.path == path)
        {
            return item.permissions;
        }
    }
    return {};
}

template <typename Callable>
void requireThrows(Callable callable, const std::string &message)
{
    try
    {
        callable();
    }
    catch (const std::exception &)
    {
        return;
    }

    throw std::runtime_error(message);
}

bool isReplacementArtifactPath(const std::string &path)
{
    const std::size_t slashIndex = path.find_last_of('/');
    const std::string name = slashIndex == std::string::npos ? path : path.substr(slashIndex + 1);
    return (name.rfind(".dirbridge-", 0) == 0 || name.rfind("dirbridge-", 0) == 0)
        && name.size() >= 4 && name.compare(name.size() - 4, 4, ".tmp") == 0;
}

bool hasReplacementArtifact(const std::vector<FileItem> &items)
{
    return std::any_of(items.begin(), items.end(), [](const FileItem &item) {
        return isReplacementArtifactPath(item.path);
    });
}

std::string replacementArtifactPath(const std::vector<FileItem> &items, const std::string &role)
{
    const std::string prefix = "dirbridge-" + role + '-';
    for (const FileItem &item : items)
    {
        if (item.name.rfind(prefix, 0) == 0 || item.name.rfind("." + prefix, 0) == 0)
        {
            return item.path;
        }
    }
    return {};
}

std::int64_t fileSizeForPath(const std::vector<FileItem> &items, const std::string &path)
{
    for (const FileItem &item : items)
    {
        if (item.path == path && item.type == FileItemType::File)
        {
            return item.size;
        }
    }
    return -1;
}

bool hasLocalReplacementArtifact(const std::filesystem::path &directory)
{
    for (const auto &entry : std::filesystem::directory_iterator(directory))
    {
        if (entry.path().filename().string().rfind(".dirbridge-", 0) == 0)
        {
            return true;
        }
    }
    return false;
}

std::string readFileText(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class ReplacementFaultRemoteFileSystem : public FakeRemoteFileSystem
{
public:
    bool failTemporaryUpload = false;
    bool failTemporaryDownload = false;
    bool failBackupRename = false;
    bool failReplaceRename = false;
    bool failRestoreRename = false;
    bool failCleanup = false;
    bool hideDotFiles = false;
    bool denyPermissionChanges = false;
    bool occupyMoveTarget = false;
    int deniedPermissionMode = -1;
    int uploadCalls = 0;
    int downloadCalls = 0;
    int renameCalls = 0;
    std::string lastUploadPath;
    std::string lastDownloadPath;

    std::vector<FileItem> listDirectory(const std::string &path) override
    {
        std::vector<FileItem> items = FakeRemoteFileSystem::listDirectory(path);
        if (hideDotFiles)
        {
            items.erase(std::remove_if(items.begin(), items.end(), [](const FileItem &item) {
                return !item.name.empty() && item.name.front() == '.';
            }), items.end());
        }
        return items;
    }

    RemoteOperationResult uploadFile(
        const std::string &localPath,
        const std::string &remotePath,
        TransferProgressCallback progress = {}) override
    {
        ++uploadCalls;
        lastUploadPath = remotePath;
        if (failTemporaryUpload && (remotePath.find("/dirbridge-upload-") != std::string::npos
            || remotePath.find("/.dirbridge-upload-") != std::string::npos))
        {
            const RemoteOperationResult uploadResult = FakeRemoteFileSystem::uploadFile(
                localPath,
                remotePath,
                std::move(progress));
            return uploadResult.success
                ? RemoteOperationResult{false, "模拟写入临时上传文件后失败"}
                : uploadResult;
        }
        return FakeRemoteFileSystem::uploadFile(localPath, remotePath, std::move(progress));
    }

    RemoteOperationResult downloadFile(
        const std::string &remotePath,
        const std::string &localPath,
        TransferProgressCallback progress = {}) override
    {
        ++downloadCalls;
        lastDownloadPath = localPath;
        const RemoteOperationResult downloadResult = FakeRemoteFileSystem::downloadFile(
            remotePath,
            localPath,
            std::move(progress));
        if (failTemporaryDownload
            && localPath.find(".dirbridge-download-directory-") != std::string::npos
            && downloadResult.success)
        {
            return {false, "模拟写入临时下载目录后失败"};
        }
        return downloadResult;
    }

    RemoteOperationResult rename(const std::string &sourcePath, const std::string &targetPath) override
    {
        ++renameCalls;
        if (failBackupRename && targetPath.find("/.dirbridge-backup-") != std::string::npos)
        {
            return {false, "模拟重命名备份失败"};
        }
        if (failReplaceRename && (sourcePath.find("/dirbridge-upload-") != std::string::npos
            || sourcePath.find("/.dirbridge-upload-") != std::string::npos))
        {
            return {false, "模拟重命名覆盖目标失败"};
        }
        if (failRestoreRename && sourcePath.find("/.dirbridge-backup-") != std::string::npos)
        {
            return {false, "模拟重命名还原备份失败"};
        }
        if (occupyMoveTarget && sourcePath.find("/dirbridge-move-") != std::string::npos)
        {
            occupyMoveTarget = false;
            const RemoteOperationResult createResult = FakeRemoteFileSystem::createFile(targetPath);
            require(createResult.success, "应能模拟其他客户端在替换前写入目标路径");
        }
        return FakeRemoteFileSystem::rename(sourcePath, targetPath);
    }

    RemoteOperationResult remove(const std::string &path) override
    {
        if (failCleanup && isReplacementArtifactPath(path))
        {
            return {false, "模拟清理临时文件或备份失败"};
        }
        return FakeRemoteFileSystem::remove(path);
    }

    RemoteOperationResult setPermissions(const std::string &path, int mode) override
    {
        if (denyPermissionChanges || mode == deniedPermissionMode)
        {
            return {false, "模拟更改文件权限失败"};
        }
        return FakeRemoteFileSystem::setPermissions(path, mode);
    }
};

void checkFakeRemoteFileSystem()
{
    SiteProfile profile;
    profile.name = "fake";
    profile.protocol = RemoteProtocol::Sftp;
    profile.host = "fake-host";
    profile.port = 22;
    profile.username = "testuser";
    profile.defaultRemotePath = "/home/testuser/remote_test";

    FakeRemoteFileSystem remote;
    RemoteOperationResult result = remote.connect(profile);
    require(result.success, "模拟远程后端应能连接指定主机");
    require(remote.isConnected(), "模拟远程后端应报告已连接");

    std::vector<FileItem> items = remote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/download", FileItemType::Directory), "缺少初始下载目录");
    require(containsPath(items, "/home/testuser/remote_test/upload", FileItemType::Directory), "缺少初始上传目录");
    require(containsPath(items, "/home/testuser/remote_test/edit", FileItemType::Directory), "缺少初始编辑目录");

    result = remote.createDirectory("/home/testuser/remote_test/new_folder");
    require(result.success, "创建目录应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/new_folder", FileItemType::Directory), "目录列表中缺少新建目录");

    result = remote.createDirectory("/home/testuser/remote_test/new_folder");
    require(!result.success, "重复创建目录应失败");

    result = remote.createDirectory("/home/testuser/missing_parent/new_folder");
    require(!result.success, "在不存在的父目录下创建目录应失败");

    result = remote.createFile("/home/testuser/remote_test/empty.txt");
    require(result.success, "创建文件应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/empty.txt", FileItemType::File), "目录列表中缺少新建文件");

    result = remote.setPermissions("/home/testuser/remote_test/empty.txt", 0750);
    require(result.success, "设置文件权限应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(permissionsForPath(items, "/home/testuser/remote_test/empty.txt") == "-rwxr-x---", "目录列表未显示更新后的权限");
    result = remote.setPermissions("/home/testuser/remote_test/empty.txt", 01000);
    require(!result.success, "设置超过 0777 的权限应失败");
    result = remote.setPermissions("/home/testuser/remote_test/missing.txt", 0644);
    require(!result.success, "为不存在的项目设置权限应失败");

    result = remote.createFile("/home/testuser/remote_test/empty.txt");
    require(!result.success, "重复创建文件应失败");

    result = remote.createFile("/home/testuser/missing_parent/empty.txt");
    require(!result.success, "在不存在的父目录下创建文件应失败");

    result = remote.rename("/home/testuser/remote_test/new_folder", "/home/testuser/remote_test/renamed_folder");
    require(result.success, "重命名目录应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/renamed_folder", FileItemType::Directory), "目录列表中缺少重命名后的目录");

    result = remote.rename("/home/testuser/remote_test/renamed_folder", "/home/testuser/remote_test/upload");
    require(!result.success, "直接重命名到已有目标应失败");

    result = remote.createFile("/home/testuser/remote_test/renamed_folder/nested.txt");
    require(result.success, "在重命名后的目录中创建文件应成功");

    result = remote.rename("/home/testuser/remote_test/renamed_folder", "/home/testuser/renamed_folder");
    require(result.success, "模拟远程后端应支持跨目录重命名");
    items = remote.listDirectory("/home/testuser");
    require(containsPath(items, "/home/testuser/renamed_folder", FileItemType::Directory), "目标父目录中缺少移入的目录");
    items = remote.listDirectory("/home/testuser/renamed_folder");
    require(containsPath(items, "/home/testuser/renamed_folder/nested.txt", FileItemType::File), "移动目录后应更新子项目路径");

    result = remote.rename("/home/testuser/renamed_folder", "/home/testuser/remote_test/renamed_folder");
    require(result.success, "将目录移回远程测试目录应成功");

    result = remote.createDirectory("/home/testuser/remote_test/upload/nested");
    require(result.success, "创建嵌套目录应成功");

    result = remote.remove("/home/testuser/remote_test/upload");
    require(!result.success, "删除非空目录应失败");

    result = remote.remove("/home/testuser/remote_test/renamed_folder/nested.txt");
    require(result.success, "删除空目录前应能删除其中的文件");

    result = remote.remove("/home/testuser/remote_test/renamed_folder");
    require(result.success, "删除空目录应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(!containsPath(items, "/home/testuser/remote_test/renamed_folder", FileItemType::Directory), "已删除的目录仍出现在目录列表中");

    result = remote.remove("/home/testuser/remote_test/missing_folder");
    require(!result.success, "删除不存在的项目应失败");

    result = remote.remove("/");
    require(!result.success, "删除根目录应失败");

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "dirbridge-core-checks";
    std::filesystem::remove_all(tempRoot);
    std::filesystem::create_directories(tempRoot);
    const std::filesystem::path uploadSource = tempRoot / "upload.txt";
    {
        std::ofstream output(uploadSource, std::ios::binary | std::ios::trunc);
        output << "hello dirbridge\n";
    }

    result = remote.uploadFile(uploadSource.string(), "/home/testuser/remote_test/upload.txt");
    require(result.success, "上传文件应成功");
    items = remote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/upload.txt", FileItemType::File), "目录列表中缺少已上传的文件");

    result = remote.uploadFile((tempRoot / "missing-upload.txt").string(), "/home/testuser/remote_test/missing-upload.txt");
    require(!result.success, "上传不存在的本地文件应失败");

    result = remote.uploadFile(uploadSource.string(), "/home/testuser/missing_parent/upload.txt");
    require(!result.success, "上传到不存在的远程父目录应失败");

    const std::filesystem::path downloadTarget = tempRoot / "download.txt";
    result = remote.downloadFile("/home/testuser/remote_test/upload.txt", downloadTarget.string());
    require(result.success, "下载文件失败。 " + result.message);
    require(std::filesystem::is_regular_file(downloadTarget), "下载目标文件应存在");

    result = remote.downloadFile("/home/testuser/remote_test/missing-download.txt", (tempRoot / "missing-download.txt").string());
    require(!result.success, "下载不存在的远程文件应失败");

    result = remote.downloadFile("/home/testuser/remote_test/upload", (tempRoot / "directory-download.txt").string());
    require(!result.success, "按文件下载远程目录应失败");

    remote.disconnect();
    require(!remote.isConnected(), "模拟远程后端应报告已断开");
    requireThrows([&remote, &profile]() { remote.listDirectory(profile.defaultRemotePath); }, "list after disconnect should throw");
    result = remote.createDirectory("/home/testuser/remote_test/after_disconnect");
    require(!result.success, "断开后创建目录应失败");
    result = remote.createFile("/home/testuser/remote_test/after_disconnect.txt");
    require(!result.success, "断开后创建文件应失败");
    result = remote.remove("/home/testuser/remote_test/upload.txt");
    require(!result.success, "断开后删除项目应失败");
    result = remote.rename("/home/testuser/remote_test/upload.txt", "/home/testuser/remote_test/renamed.txt");
    require(!result.success, "断开后重命名应失败");
    result = remote.uploadFile(uploadSource.string(), "/home/testuser/remote_test/after_disconnect.txt");
    require(!result.success, "断开后上传应失败");
    result = remote.downloadFile("/home/testuser/remote_test/upload.txt", (tempRoot / "after-disconnect.txt").string());
    require(!result.success, "断开后下载应失败");
}

void checkFileReplacement()
{
    SiteProfile profile;
    profile.name = "replacement-fake";
    profile.protocol = RemoteProtocol::Sftp;
    profile.host = "fake-host";
    profile.port = 22;
    profile.username = "testuser";
    profile.defaultRemotePath = "/home/testuser/remote_test";

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "dirbridge-file-replacement-checks";
    std::filesystem::remove_all(tempRoot);
    std::filesystem::create_directories(tempRoot);
    const std::filesystem::path originalSource = tempRoot / "original.txt";
    const std::filesystem::path replacementSource = tempRoot / "replacement.txt";
    {
        std::ofstream output(originalSource, std::ios::binary | std::ios::trunc);
        output << "old";
    }
    {
        std::ofstream output(replacementSource, std::ios::binary | std::ios::trunc);
        output << "new replacement content";
    }
    const auto originalSize = static_cast<std::int64_t>(std::filesystem::file_size(originalSource));
    const auto replacementSize = static_cast<std::int64_t>(std::filesystem::file_size(replacementSource));
    const std::string remoteTarget = "/home/testuser/remote_test/replaced.txt";

    const auto seedTarget = [&](ReplacementFaultRemoteFileSystem &remote) {
        RemoteOperationResult result = remote.connect(profile);
        require(result.success, "覆盖测试的模拟远程后端应能连接");
        result = remote.uploadFile(originalSource.string(), remoteTarget);
        require(result.success, "应能上传文件以准备覆盖目标");
        remote.uploadCalls = 0;
        remote.renameCalls = 0;
        remote.lastUploadPath.clear();
    };

    ReplacementFaultRemoteFileSystem successfulRemote;
    seedTarget(successfulRemote);
    RemoteOperationResult result = successfulRemote.setPermissions(remoteTarget, 0777);
    require(result.success, "设置覆盖目标的初始权限应成功");
    result = file_replacement::uploadFileReplacing(
        successfulRemote,
        replacementSource.string(),
        remoteTarget);
    require(result.success, "安全覆盖远程文件失败。 " + result.message);
    std::vector<FileItem> items = successfulRemote.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == replacementSize, "安全覆盖后目标应包含新文件");
    require(permissionsForPath(items, remoteTarget) == "-rwxrwxrwx", "覆盖远程文件应保留原目标权限");
    require(!hasReplacementArtifact(items), "成功覆盖远程文件后应清理所有临时文件和备份");
    require(successfulRemote.uploadCalls == 1
            && successfulRemote.lastUploadPath.find("/dirbridge-upload-") != std::string::npos,
        "覆盖远程文件时应只上传一个临时文件");
    require(successfulRemote.renameCalls == 2, "覆盖远程文件时应先备份，再替换目标");

    result = successfulRemote.uploadFile(originalSource.string(), remoteTarget);
    require(result.success, "重置覆盖目标应成功");
    result = file_replacement::uploadFileReplacing(
        successfulRemote,
        replacementSource.string(),
        remoteTarget,
        [](std::int64_t, std::int64_t) { return false; });
    require(!result.success, "取消远程覆盖后操作应返回失败");
    items = successfulRemote.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == originalSize, "取消远程覆盖应保留原目标");
    require(!hasReplacementArtifact(items), "取消远程覆盖应清理临时文件");

    ReplacementFaultRemoteFileSystem temporaryUploadFailure;
    seedTarget(temporaryUploadFailure);
    temporaryUploadFailure.failTemporaryUpload = true;
    result = file_replacement::uploadFileReplacing(temporaryUploadFailure, replacementSource.string(), remoteTarget);
    require(!result.success, "模拟临时上传失败时应中止覆盖");
    items = temporaryUploadFailure.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == originalSize, "临时文件上传失败时应保留原目标");
    require(!hasReplacementArtifact(items), "临时文件上传失败时应清理已写入的部分文件");

    ReplacementFaultRemoteFileSystem temporaryCleanupFailure;
    seedTarget(temporaryCleanupFailure);
    temporaryCleanupFailure.failTemporaryUpload = true;
    temporaryCleanupFailure.failCleanup = true;
    result = file_replacement::uploadFileReplacing(temporaryCleanupFailure, replacementSource.string(), remoteTarget);
    require(!result.success, "应报告临时文件清理失败");
    items = temporaryCleanupFailure.listDirectory(profile.defaultRemotePath);
    const std::string retainedTemporary = replacementArtifactPath(items, "upload");
    require(fileSizeForPath(items, remoteTarget) == originalSize,
        "临时文件清理失败时应保留原目标");
    require(!retainedTemporary.empty() && result.message.find(retainedTemporary) != std::string::npos,
        "临时文件清理失败时应报告残留的临时路径");

    ReplacementFaultRemoteFileSystem backupFailure;
    seedTarget(backupFailure);
    backupFailure.failBackupRename = true;
    result = file_replacement::uploadFileReplacing(backupFailure, replacementSource.string(), remoteTarget);
    require(!result.success, "模拟备份失败时应中止覆盖");
    items = backupFailure.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == originalSize, "备份失败时应保留原目标");
    require(!hasReplacementArtifact(items), "备份失败时应清理已上传的临时文件");

    ReplacementFaultRemoteFileSystem replaceFailure;
    seedTarget(replaceFailure);
    replaceFailure.failReplaceRename = true;
    result = file_replacement::uploadFileReplacing(replaceFailure, replacementSource.string(), remoteTarget);
    require(!result.success && result.message.find("已从备份恢复原文件") != std::string::npos,
        "覆盖失败时应报告回滚成功");
    items = replaceFailure.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == originalSize, "覆盖失败时应恢复原目标");
    require(!hasReplacementArtifact(items), "回滚成功后应清理覆盖留下的临时文件和备份");

    ReplacementFaultRemoteFileSystem restoreFailure;
    seedTarget(restoreFailure);
    restoreFailure.failReplaceRename = true;
    restoreFailure.failRestoreRename = true;
    result = file_replacement::uploadFileReplacing(restoreFailure, replacementSource.string(), remoteTarget);
    require(!result.success, "模拟回滚失败时应报告覆盖失败");
    items = restoreFailure.listDirectory(profile.defaultRemotePath);
    const std::string retainedBackup = replacementArtifactPath(items, "backup");
    require(!retainedBackup.empty(), "回滚失败时应保留原文件备份");
    require(result.message.find(retainedBackup) != std::string::npos,
        "回滚失败时应报告保留的备份路径");

    ReplacementFaultRemoteFileSystem cleanupFailure;
    seedTarget(cleanupFailure);
    cleanupFailure.failCleanup = true;
    result = file_replacement::uploadFileReplacing(cleanupFailure, replacementSource.string(), remoteTarget);
    require(!result.success, "应报告备份清理失败");
    items = cleanupFailure.listDirectory(profile.defaultRemotePath);
    const std::string retainedCleanupBackup = replacementArtifactPath(items, "backup");
    require(fileSizeForPath(items, remoteTarget) == replacementSize,
        "备份清理失败时应保留已覆盖的新文件");
    require(!retainedCleanupBackup.empty() && result.message.find(retainedCleanupBackup) != std::string::npos,
        "备份清理失败时应报告保留的备份路径");

    ReplacementFaultRemoteFileSystem invalidTargetRemote;
    seedTarget(invalidTargetRemote);
    result = invalidTargetRemote.createDirectory("/home/testuser/remote_test/replacement-directory");
    require(result.success, "应能创建用作覆盖目标的测试目录");
    result = file_replacement::uploadFileReplacing(
        invalidTargetRemote,
        replacementSource.string(),
        "/home/testuser/remote_test/replacement-directory");
    require(!result.success, "远程文件覆盖应拒绝目录目标");
    result = file_replacement::uploadFileReplacing(
        invalidTargetRemote,
        replacementSource.string(),
        "/home/testuser/remote_test/missing-replacement.txt");
    require(!result.success, "远程文件覆盖应拒绝不存在的目标");
    items = invalidTargetRemote.listDirectory(profile.defaultRemotePath);
    require(containsPath(items, "/home/testuser/remote_test/replacement-directory", FileItemType::Directory),
        "拒绝覆盖目录后应保留该目录");
    require(!hasReplacementArtifact(items), "拒绝覆盖无效目标时应避免创建临时文件或备份");

    ReplacementFaultRemoteFileSystem ftpStyleRemote;
    seedTarget(ftpStyleRemote);
    ftpStyleRemote.hideDotFiles = true;
    ftpStyleRemote.denyPermissionChanges = true;
    result = file_replacement::uploadFileReplacing(ftpStyleRemote, replacementSource.string(), remoteTarget);
    require(result.success, "服务器隐藏点文件且不支持改权限时，同权限的上传覆盖仍应成功");
    ftpStyleRemote.hideDotFiles = false;
    items = ftpStyleRemote.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == replacementSize
            && permissionsForPath(items, remoteTarget) == "-rw-r--r--" && !hasReplacementArtifact(items),
        "上传覆盖应保留确认过的原权限，并清理目录列表隐藏的备份");

    const std::string moveSourceParent = profile.defaultRemotePath + "/move-source";
    const std::string moveSource = moveSourceParent + "/replaced.txt";
    const auto seedMoveSource = [&](ReplacementFaultRemoteFileSystem &remote) {
        seedTarget(remote);
        require(remote.setPermissions(remoteTarget, 0777).success, "设置移动覆盖目标的初始权限应成功");
        require(remote.createDirectory(moveSourceParent).success, "应能创建源文件所在的目录");
        require(remote.uploadFile(replacementSource.string(), moveSource).success, "应能创建待移动的源文件");
    };

    ReplacementFaultRemoteFileSystem successfulMove;
    seedMoveSource(successfulMove);
    result = file_replacement::moveFileReplacing(successfulMove, moveSource, remoteTarget);
    require(result.success, "远程移动覆盖失败。 " + result.message);
    items = successfulMove.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == replacementSize
            && permissionsForPath(items, remoteTarget) == "-rwxrwxrwx",
        "远程移动覆盖后应写入源文件内容，并保留原目标权限");
    require(successfulMove.listDirectory(moveSourceParent).empty() && !hasReplacementArtifact(items),
        "远程移动成功后源路径应为空，备份应已清理");

    ReplacementFaultRemoteFileSystem movePermissionFailure;
    seedMoveSource(movePermissionFailure);
    movePermissionFailure.deniedPermissionMode = 0777;
    result = file_replacement::moveFileReplacing(movePermissionFailure, moveSource, remoteTarget);
    require(!result.success, "无法保留目标权限时应中止远程移动覆盖");
    items = movePermissionFailure.listDirectory(profile.defaultRemotePath);
    require(fileSizeForPath(items, remoteTarget) == originalSize
            && permissionsForPath(items, remoteTarget) == "-rwxrwxrwx" && !hasReplacementArtifact(items),
        "远程移动覆盖失败后应恢复原目标及其权限");
    items = movePermissionFailure.listDirectory(moveSourceParent);
    require(fileSizeForPath(items, moveSource) == replacementSize && permissionsForPath(items, moveSource) == "-rw-r--r--",
        "远程移动覆盖失败后应恢复源文件及其权限");

    ReplacementFaultRemoteFileSystem moveTargetOccupied;
    seedMoveSource(moveTargetOccupied);
    moveTargetOccupied.occupyMoveTarget = true;
    result = file_replacement::moveFileReplacing(moveTargetOccupied, moveSource, remoteTarget);
    require(!result.success, "移动期间目标被其他客户端占用时应报告失败");
    items = moveTargetOccupied.listDirectory(profile.defaultRemotePath);
    const std::string occupiedTargetBackup = replacementArtifactPath(items, "backup");
    require(!occupiedTargetBackup.empty() && fileSizeForPath(items, occupiedTargetBackup) == originalSize
            && result.message.find(occupiedTargetBackup) != std::string::npos
            && fileSizeForPath(items, remoteTarget) == 0,
        "回滚遇到新建的目标文件时应保留该文件，并报告原目标的备份位置");
    items = moveTargetOccupied.listDirectory(moveSourceParent);
    require(fileSizeForPath(items, moveSource) == replacementSize && permissionsForPath(items, moveSource) == "-rw-r--r--",
        "目标路径被占用时应恢复源文件及其权限");

    ReplacementFaultRemoteFileSystem ordinaryTransferRemote;
    seedTarget(ordinaryTransferRemote);
    TransferQueue ordinaryQueue;
    TransferJob ordinaryUpload;
    ordinaryUpload.id = "ordinary-upload";
    ordinaryUpload.name = "ordinary.txt";
    ordinaryUpload.direction = TransferDirection::Upload;
    ordinaryUpload.localPath = replacementSource.string();
    ordinaryUpload.remotePath = "/home/testuser/remote_test/ordinary.txt";
    ordinaryQueue.enqueue(ordinaryUpload);
    TransferManager ordinaryManager(ordinaryTransferRemote, ordinaryQueue);
    ordinaryManager.processPending();
    require(ordinaryQueue.find(ordinaryUpload.id)->status == TransferStatus::Completed,
        "普通上传应完成");
    require(ordinaryTransferRemote.lastUploadPath == ordinaryUpload.remotePath
            && ordinaryTransferRemote.renameCalls == 0,
        "普通上传应直接写入目标，并且没有覆盖临时文件或备份");

    result = ordinaryTransferRemote.uploadFile(originalSource.string(), remoteTarget);
    require(result.success, "重置传输管理器的覆盖目标应成功");
    ordinaryTransferRemote.uploadCalls = 0;
    ordinaryTransferRemote.renameCalls = 0;
    ordinaryTransferRemote.lastUploadPath.clear();
    TransferQueue replacementQueue;
    TransferJob replacementUpload = ordinaryUpload;
    replacementUpload.id = "replacement-upload";
    replacementUpload.remotePath = remoteTarget;
    replacementUpload.replaceExisting = true;
    replacementQueue.enqueue(replacementUpload);
    TransferManager replacementManager(ordinaryTransferRemote, replacementQueue);
    replacementManager.processPending();
    require(replacementQueue.find(replacementUpload.id)->status == TransferStatus::Completed,
        "覆盖上传任务应完成");
    require(ordinaryTransferRemote.lastUploadPath.find("/dirbridge-upload-") != std::string::npos
            && ordinaryTransferRemote.renameCalls == 2,
        "覆盖上传任务应使用安全覆盖流程");

    FakeRemoteFileSystem downloadRemote;
    result = downloadRemote.connect(profile);
    require(result.success, "下载覆盖测试的模拟远程后端应能连接");
    const std::filesystem::path localTarget = tempRoot / "download-target.txt";
    {
        std::ofstream output(localTarget, std::ios::binary | std::ios::trunc);
        output << "preserve local original";
    }
    result = file_replacement::downloadFileReplacing(
        downloadRemote,
        "/home/testuser/remote_test/readme.txt",
        localTarget.string());
    require(result.success, "下载覆盖本地文件失败。 " + result.message);
    require(readFileText(localTarget).find("fake remote file:") == 0,
        "下载覆盖后本地目标应包含下载的内容");
    require(!hasLocalReplacementArtifact(tempRoot), "成功覆盖本地文件后应清理所有临时文件和备份");

    {
        std::ofstream output(localTarget, std::ios::binary | std::ios::trunc);
        output << "preserve canceled local original";
    }
    result = file_replacement::downloadFileReplacing(
        downloadRemote,
        "/home/testuser/remote_test/readme.txt",
        localTarget.string(),
        [](std::int64_t, std::int64_t) { return false; });
    require(!result.success, "取消本地覆盖后操作应返回失败");
    require(readFileText(localTarget) == "preserve canceled local original",
        "取消本地覆盖应保留原文件内容");
    require(!hasLocalReplacementArtifact(tempRoot), "取消本地覆盖应清理临时文件");

    const std::filesystem::path missingLocalTarget = tempRoot / "missing-target.txt";
    result = file_replacement::downloadFileReplacing(
        downloadRemote,
        "/home/testuser/remote_test/readme.txt",
        missingLocalTarget.string());
    require(!result.success && !std::filesystem::exists(missingLocalTarget),
        "本地文件覆盖应拒绝不存在的目标");

    const std::filesystem::path directoryTarget = tempRoot / "directory-target";
    std::filesystem::create_directories(directoryTarget);
    result = file_replacement::downloadFileReplacing(
        downloadRemote,
        "/home/testuser/remote_test/readme.txt",
        directoryTarget.string());
    require(!result.success && std::filesystem::is_directory(directoryTarget),
        "本地文件覆盖应拒绝目录目标");

    ReplacementFaultRemoteFileSystem managerDownloadRemote;
    result = managerDownloadRemote.connect(profile);
    require(result.success, "传输管理器下载测试的模拟远程后端应能连接");
    const std::filesystem::path ordinaryDownloadTarget = tempRoot / "ordinary-download.txt";
    TransferQueue ordinaryDownloadQueue;
    TransferJob ordinaryDownload;
    ordinaryDownload.id = "ordinary-download";
    ordinaryDownload.name = "ordinary-download.txt";
    ordinaryDownload.direction = TransferDirection::Download;
    ordinaryDownload.remotePath = "/home/testuser/remote_test/readme.txt";
    ordinaryDownload.localPath = ordinaryDownloadTarget.string();
    ordinaryDownloadQueue.enqueue(ordinaryDownload);
    TransferManager ordinaryDownloadManager(managerDownloadRemote, ordinaryDownloadQueue);
    ordinaryDownloadManager.processPending();
    require(ordinaryDownloadQueue.find(ordinaryDownload.id)->status == TransferStatus::Completed,
        "普通下载应完成");
    require(managerDownloadRemote.downloadCalls == 1
            && managerDownloadRemote.lastDownloadPath == ordinaryDownload.localPath,
        "普通下载应直接写入目标路径");

    const std::filesystem::path replacementDownloadTarget = tempRoot / "replacement-download.txt";
    {
        std::ofstream output(replacementDownloadTarget, std::ios::binary | std::ios::trunc);
        output << "replace this local file";
    }
    managerDownloadRemote.downloadCalls = 0;
    managerDownloadRemote.lastDownloadPath.clear();
    TransferQueue replacementDownloadQueue;
    TransferJob replacementDownload = ordinaryDownload;
    replacementDownload.id = "replacement-download";
    replacementDownload.localPath = replacementDownloadTarget.string();
    replacementDownload.replaceExisting = true;
    replacementDownloadQueue.enqueue(replacementDownload);
    TransferManager replacementDownloadManager(managerDownloadRemote, replacementDownloadQueue);
    replacementDownloadManager.processPending();
    require(replacementDownloadQueue.find(replacementDownload.id)->status == TransferStatus::Completed,
        "覆盖下载任务应完成");
    require(managerDownloadRemote.downloadCalls == 1
            && managerDownloadRemote.lastDownloadPath.find(".dirbridge-download-") != std::string::npos
            && managerDownloadRemote.lastDownloadPath != replacementDownload.localPath,
        "覆盖下载任务应使用本地临时路径");
    require(readFileText(replacementDownloadTarget).find("fake remote file:") == 0,
        "覆盖下载任务应将下载内容写入目标文件");
    require(!hasLocalReplacementArtifact(tempRoot),
        "传输管理器完成下载后应清理本地临时文件和备份");
}

void checkDirectoryReplacement()
{
    SiteProfile profile;
    profile.name = "directory-replacement-fake";
    profile.protocol = RemoteProtocol::Sftp;
    profile.host = "fake-host";
    profile.port = 22;
    profile.username = "testuser";
    profile.defaultRemotePath = "/home/testuser/remote_test";

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path()
        / "dirbridge-directory-replacement-checks";
    std::filesystem::remove_all(tempRoot);
    const std::filesystem::path sourceRoot = tempRoot / "replacement-folder";
    const std::filesystem::path nestedRoot = sourceRoot / "nested";
    std::filesystem::create_directories(nestedRoot / "empty-child");
    {
        std::ofstream output(sourceRoot / "new-root.txt", std::ios::binary | std::ios::trunc);
        output << "new root content";
    }
    {
        std::ofstream output(nestedRoot / "new-nested.txt", std::ios::binary | std::ios::trunc);
        output << "new nested content";
    }

    const std::string remoteTarget = "/home/testuser/remote_test/replacement-folder";
    const std::string oldOnlyPath = remoteTarget + "/old-only.txt";
    const std::string newRootPath = remoteTarget + "/new-root.txt";
    const std::string newNestedDirectory = remoteTarget + "/nested";
    const std::string newNestedPath = newNestedDirectory + "/new-nested.txt";
    const std::string emptyDirectoryPath = newNestedDirectory + "/empty-child";

    const auto seedTarget = [&](ReplacementFaultRemoteFileSystem &remote) {
        RemoteOperationResult result = remote.connect(profile);
        require(result.success, "目录覆盖测试的模拟远程后端应能连接");
        result = remote.createDirectory(remoteTarget);
        require(result.success, "应能创建用于覆盖的目标目录");
        result = remote.createFile(oldOnlyPath);
        require(result.success, "应能创建仅存在于原目录中的文件");
        remote.uploadCalls = 0;
        remote.downloadCalls = 0;
        remote.renameCalls = 0;
        remote.lastUploadPath.clear();
        remote.lastDownloadPath.clear();
    };

    ReplacementFaultRemoteFileSystem successfulRemote;
    seedTarget(successfulRemote);
    int pendingEntryEvents = 0;
    int runningEntryEvents = 0;
    int completedEntryEvents = 0;
    int failedEntryEvents = 0;
    RemoteOperationResult result = file_replacement::uploadDirectoryReplacing(
        successfulRemote,
        sourceRoot.string(),
        remoteTarget,
        {},
        [&](const std::string &, std::int64_t, std::int64_t, file_replacement::DirectoryEntryTransferState state) {
            pendingEntryEvents += state == file_replacement::DirectoryEntryTransferState::Pending ? 1 : 0;
            runningEntryEvents += state == file_replacement::DirectoryEntryTransferState::Running ? 1 : 0;
            completedEntryEvents += state == file_replacement::DirectoryEntryTransferState::Completed ? 1 : 0;
            failedEntryEvents += state == file_replacement::DirectoryEntryTransferState::Failed ? 1 : 0;
        });
    require(result.success, "安全覆盖远程目录失败。 " + result.message);
    std::vector<FileItem> items = successfulRemote.listDirectory(profile.defaultRemotePath);
    require(!hasReplacementArtifact(items), "成功覆盖目录后应清理所有临时目录和备份");
    items = successfulRemote.listDirectory(remoteTarget);
    require(!containsPath(items, oldOnlyPath, FileItemType::File),
        "覆盖目录后应移除仅存在于原目标中的内容");
    require(containsPath(items, newRootPath, FileItemType::File)
            && containsPath(items, newNestedDirectory, FileItemType::Directory),
        "覆盖目录后目标应包含根目录文件和嵌套目录");
    items = successfulRemote.listDirectory(newNestedDirectory);
    require(containsPath(items, newNestedPath, FileItemType::File)
            && containsPath(items, emptyDirectoryPath, FileItemType::Directory),
        "覆盖目录后应保留嵌套文件和空目录");
    require(successfulRemote.uploadCalls == 2 && successfulRemote.renameCalls == 2,
        "覆盖目录时应上传每个文件，然后执行两次重命名");
    require(pendingEntryEvents == 2 && runningEntryEvents >= 2
            && completedEntryEvents == 2 && failedEntryEvents == 0,
        "覆盖目录时应为每个文件报告等待中、传输中和已完成状态");

    ReplacementFaultRemoteFileSystem canceledRemote;
    seedTarget(canceledRemote);
    result = file_replacement::uploadDirectoryReplacing(
        canceledRemote,
        sourceRoot.string(),
        remoteTarget,
        [](std::int64_t, std::int64_t) { return false; });
    require(!result.success, "取消目录覆盖后操作应返回失败");
    items = canceledRemote.listDirectory(remoteTarget);
    require(containsPath(items, oldOnlyPath, FileItemType::File),
        "取消目录覆盖应保留原目录");
    require(!hasReplacementArtifact(canceledRemote.listDirectory(profile.defaultRemotePath)),
        "取消目录覆盖应清理临时目录");

    ReplacementFaultRemoteFileSystem uploadFailure;
    seedTarget(uploadFailure);
    uploadFailure.failTemporaryUpload = true;
    result = file_replacement::uploadDirectoryReplacing(uploadFailure, sourceRoot.string(), remoteTarget);
    require(!result.success, "上传临时目录失败时应中止覆盖");
    items = uploadFailure.listDirectory(remoteTarget);
    require(containsPath(items, oldOnlyPath, FileItemType::File),
        "目录上传失败时应保留原目录");
    require(!hasReplacementArtifact(uploadFailure.listDirectory(profile.defaultRemotePath)),
        "目录上传失败时应递归清理临时目录");

    ReplacementFaultRemoteFileSystem backupFailure;
    seedTarget(backupFailure);
    backupFailure.failBackupRename = true;
    result = file_replacement::uploadDirectoryReplacing(backupFailure, sourceRoot.string(), remoteTarget);
    require(!result.success, "重命名目录备份失败时应中止覆盖");
    require(containsPath(backupFailure.listDirectory(remoteTarget), oldOnlyPath, FileItemType::File),
        "目录备份失败时应保留原目录");
    require(!hasReplacementArtifact(backupFailure.listDirectory(profile.defaultRemotePath)),
        "目录备份失败时应清理已上传的临时目录");

    ReplacementFaultRemoteFileSystem replaceFailure;
    seedTarget(replaceFailure);
    replaceFailure.failReplaceRename = true;
    result = file_replacement::uploadDirectoryReplacing(replaceFailure, sourceRoot.string(), remoteTarget);
    require(!result.success && result.message.find("已从备份恢复原目录") != std::string::npos,
        "覆盖目录失败时应报告回滚成功");
    require(containsPath(replaceFailure.listDirectory(remoteTarget), oldOnlyPath, FileItemType::File),
        "覆盖目录失败时应恢复原内容");
    require(!hasReplacementArtifact(replaceFailure.listDirectory(profile.defaultRemotePath)),
        "目录回滚成功后应清理临时目录和备份");

    ReplacementFaultRemoteFileSystem restoreFailure;
    seedTarget(restoreFailure);
    restoreFailure.failReplaceRename = true;
    restoreFailure.failRestoreRename = true;
    result = file_replacement::uploadDirectoryReplacing(restoreFailure, sourceRoot.string(), remoteTarget);
    require(!result.success, "目录回滚失败时应报告覆盖失败");
    items = restoreFailure.listDirectory(profile.defaultRemotePath);
    const std::string retainedBackup = replacementArtifactPath(items, "backup-directory");
    require(!retainedBackup.empty() && result.message.find(retainedBackup) != std::string::npos,
        "目录回滚失败时应保留备份并报告备份路径");
    require(containsPath(restoreFailure.listDirectory(retainedBackup), retainedBackup + "/old-only.txt", FileItemType::File),
        "保留的目录备份中应仍有原始数据");

    ReplacementFaultRemoteFileSystem cleanupFailure;
    seedTarget(cleanupFailure);
    cleanupFailure.failCleanup = true;
    result = file_replacement::uploadDirectoryReplacing(cleanupFailure, sourceRoot.string(), remoteTarget);
    require(!result.success, "应报告目录备份清理失败");
    items = cleanupFailure.listDirectory(profile.defaultRemotePath);
    const std::string retainedCleanupBackup = replacementArtifactPath(items, "backup-directory");
    require(!retainedCleanupBackup.empty() && result.message.find(retainedCleanupBackup) != std::string::npos,
        "目录清理失败时应报告保留的目录备份路径");
    require(containsPath(cleanupFailure.listDirectory(remoteTarget), newRootPath, FileItemType::File),
        "目录备份清理失败时应保留已覆盖的新目录");

    ReplacementFaultRemoteFileSystem managerRemote;
    seedTarget(managerRemote);
    TransferQueue replacementQueue;
    TransferJob replacementJob;
    replacementJob.id = "directory-replacement";
    replacementJob.name = "replacement-folder";
    replacementJob.kind = TransferJobKind::DirectoryReplacement;
    replacementJob.direction = TransferDirection::Upload;
    replacementJob.localPath = sourceRoot.string();
    replacementJob.remotePath = remoteTarget;
    replacementJob.replaceExisting = true;
    replacementQueue.enqueue(replacementJob);
    TransferManager replacementManager(managerRemote, replacementQueue);
    replacementManager.processPending();
    require(replacementQueue.find(replacementJob.id)->status == TransferStatus::Completed,
        "传输管理器应能执行目录覆盖任务");
    require(containsPath(managerRemote.listDirectory(remoteTarget), newRootPath, FileItemType::File),
        "目录覆盖任务应将新内容写入目标目录");

    const auto seedDownloadSource = [&](ReplacementFaultRemoteFileSystem &remote) {
        seedTarget(remote);
        const RemoteOperationResult uploadResult = file_replacement::uploadDirectoryReplacing(
            remote,
            sourceRoot.string(),
            remoteTarget);
        require(uploadResult.success, "应能准备目录覆盖下载的源目录");
        remote.uploadCalls = 0;
        remote.downloadCalls = 0;
        remote.renameCalls = 0;
        remote.lastUploadPath.clear();
        remote.lastDownloadPath.clear();
    };
    const auto seedLocalDownloadTarget = [&](const std::filesystem::path &target) {
        std::filesystem::remove_all(target);
        std::filesystem::create_directories(target);
        std::ofstream output(target / "old-only.txt", std::ios::binary | std::ios::trunc);
        output << "preserve old local directory";
    };

    const std::filesystem::path localDownloadTarget = tempRoot / "download-target";
    ReplacementFaultRemoteFileSystem successfulDownloadRemote;
    seedDownloadSource(successfulDownloadRemote);
    seedLocalDownloadTarget(localDownloadTarget);
    result = file_replacement::downloadDirectoryReplacing(
        successfulDownloadRemote,
        remoteTarget,
        localDownloadTarget.string());
    require(result.success, "安全覆盖本地目录失败。 " + result.message);
    require(!std::filesystem::exists(localDownloadTarget / "old-only.txt"),
        "本地目录覆盖应移除仅存在于旧目标中的内容");
    require(std::filesystem::is_regular_file(localDownloadTarget / "new-root.txt")
            && std::filesystem::is_regular_file(localDownloadTarget / "nested" / "new-nested.txt")
            && std::filesystem::is_directory(localDownloadTarget / "nested" / "empty-child"),
        "本地目录覆盖后应包含文件、嵌套目录和空目录");
    require(successfulDownloadRemote.downloadCalls == 2,
        "本地目录覆盖应下载每个远程文件");
    require(!hasLocalReplacementArtifact(tempRoot),
        "成功覆盖本地目录后应清理所有临时目录和备份");

    ReplacementFaultRemoteFileSystem canceledDownloadRemote;
    seedDownloadSource(canceledDownloadRemote);
    seedLocalDownloadTarget(localDownloadTarget);
    result = file_replacement::downloadDirectoryReplacing(
        canceledDownloadRemote,
        remoteTarget,
        localDownloadTarget.string(),
        [](std::int64_t, std::int64_t) { return false; });
    require(!result.success, "取消本地目录覆盖后操作应返回失败");
    require(std::filesystem::is_regular_file(localDownloadTarget / "old-only.txt"),
        "取消本地目录覆盖应保留原目录");
    require(!hasLocalReplacementArtifact(tempRoot),
        "取消本地目录覆盖应清理临时目录");

    ReplacementFaultRemoteFileSystem failedDownloadRemote;
    seedDownloadSource(failedDownloadRemote);
    seedLocalDownloadTarget(localDownloadTarget);
    failedDownloadRemote.failTemporaryDownload = true;
    result = file_replacement::downloadDirectoryReplacing(
        failedDownloadRemote,
        remoteTarget,
        localDownloadTarget.string());
    require(!result.success, "下载到临时目录失败时应中止覆盖");
    require(std::filesystem::is_regular_file(localDownloadTarget / "old-only.txt"),
        "目录下载失败时应保留原本地目录");
    require(!hasLocalReplacementArtifact(tempRoot),
        "目录下载失败时应递归清理本地临时目录");

    ReplacementFaultRemoteFileSystem managerDownloadRemote;
    seedDownloadSource(managerDownloadRemote);
    seedLocalDownloadTarget(localDownloadTarget);
    TransferQueue downloadReplacementQueue;
    TransferJob downloadReplacementJob;
    downloadReplacementJob.id = "directory-download-replacement";
    downloadReplacementJob.name = "replacement-folder";
    downloadReplacementJob.kind = TransferJobKind::DirectoryReplacement;
    downloadReplacementJob.direction = TransferDirection::Download;
    downloadReplacementJob.localPath = localDownloadTarget.string();
    downloadReplacementJob.remotePath = remoteTarget;
    downloadReplacementJob.replaceExisting = true;
    downloadReplacementQueue.enqueue(downloadReplacementJob);
    TransferManager downloadReplacementManager(managerDownloadRemote, downloadReplacementQueue);
    downloadReplacementManager.processPending();
    require(downloadReplacementQueue.find(downloadReplacementJob.id)->status == TransferStatus::Completed,
        "传输管理器应能执行目录覆盖下载任务");
    require(std::filesystem::is_regular_file(localDownloadTarget / "new-root.txt")
            && !std::filesystem::exists(localDownloadTarget / "old-only.txt"),
        "目录覆盖下载任务应将远程目录内容写入本地目标");
    require(!hasLocalReplacementArtifact(tempRoot),
        "传输管理器完成目录覆盖下载后应清理本地临时目录和备份");

    std::filesystem::remove_all(tempRoot);
}

void checkExternalEditDocumentAndFileCache()
{
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "dirbridge-external-edit-checks";
    std::filesystem::remove_all(tempRoot);

    FileCache cache(tempRoot);
    const FileCacheEntry firstEntry = cache.createEntry("session-a", "/remote/settings.json");
    const FileCacheEntry sameEntry = cache.createEntry("session-a", "/remote/settings.json");
    const FileCacheEntry sameNameDifferentPath = cache.createEntry("session-a", "/other/settings.json");
    const FileCacheEntry differentSession = cache.createEntry("session-b", "/remote/settings.json");

    require(firstEntry.documentId == sameEntry.documentId, "同一份外部编辑文档应复用缓存键");
    require(firstEntry.directory != sameNameDifferentPath.directory, "同名的远程文件应使用独立的缓存目录");
    require(firstEntry.directory != differentSession.directory, "不同会话应使用独立的缓存目录");
    require(firstEntry.workingFilePath.filename() == "settings.json", "编辑缓存中的工作文件应保留远程文件名");
    require(firstEntry.workingFilePath.extension() == ".json", "缓存工作文件应保留安全的扩展名");

    const FileCacheEntry reservedNameEntry = cache.createEntry("session-a", "/remote/CON.txt");
    const FileCacheEntry invalidNameEntry = cache.createEntry("session-a", "/remote/a?b.cpp ");
    require(reservedNameEntry.workingFilePath.filename() == "content.txt", "遇到 Windows 保留文件名时应使用安全的备用名称");
    require(invalidNameEntry.workingFilePath.filename() == "a_b.cpp", "编辑缓存文件名应清理非法字符和末尾空格");

    FileCacheResult cacheResult = cache.prepareEntry(firstEntry);
    require(cacheResult.success, "应能准备外部编辑缓存目录");
    {
        std::ofstream temporaryFile(firstEntry.downloadTemporaryPath, std::ios::binary);
        temporaryFile << "first version";
    }
    cacheResult = cache.commitDownloadedFile(firstEntry);
    require(cacheResult.success, "下载的编辑缓存文件应能安全写入");
    require(!std::filesystem::exists(firstEntry.downloadTemporaryPath), "提交后应移走临时编辑缓存文件");

    {
        std::ofstream temporaryFile(firstEntry.downloadTemporaryPath, std::ios::binary);
        temporaryFile << "fresh remote version";
    }
    cacheResult = cache.commitDownloadedFile(firstEntry);
    require(cacheResult.success, "保留旧编辑缓存时应允许重新下载");
    bool recoveredWorkingCopy = false;
    for (const std::filesystem::directory_entry &snapshot : std::filesystem::directory_iterator(firstEntry.snapshotsDirectory))
    {
        recoveredWorkingCopy = recoveredWorkingCopy || snapshot.path().filename().string().rfind("recovered-", 0) == 0;
    }
    require(recoveredWorkingCopy, "被替换的编辑缓存工作文件应保留为恢复快照");

    std::filesystem::path firstSnapshot;
    cacheResult = cache.createUploadSnapshot(firstEntry, 1, firstSnapshot);
    require(cacheResult.success, "应能创建第一份编辑上传快照");
    {
        std::ifstream snapshot(firstSnapshot, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(snapshot)), std::istreambuf_iterator<char>());
        require(content == "fresh remote version", "编辑上传快照的内容不符");
    }
    {
        std::ofstream workingFile(firstEntry.workingFilePath, std::ios::binary | std::ios::trunc);
        workingFile << "second version";
    }
    {
        std::ifstream snapshot(firstSnapshot, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(snapshot)), std::istreambuf_iterator<char>());
        require(content == "fresh remote version", "后续保存应保留已有上传快照的内容");
    }
    std::filesystem::path retriedSnapshot;
    cacheResult = cache.createUploadSnapshot(firstEntry, 1, retriedSnapshot);
    require(cacheResult.success && retriedSnapshot == firstSnapshot, "编辑上传失败后应能刷新同一版本的快照");
    {
        std::ifstream snapshot(retriedSnapshot, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(snapshot)), std::istreambuf_iterator<char>());
        require(content == "second version", "刷新后的编辑上传快照应包含重试内容");
    }

    ExternalEditDocument document("session-a", "/remote/settings.json", firstEntry);
    const RemoteFileRevision originalRevision{13, "2026-07-11 16:30:00", true};
    document.completeDownload(originalRevision);
    require(document.state() == ExternalEditState::EditingClean, "外部编辑文档下载后应处于无修改状态");

    document.markLocalFileChanged();
    const std::optional<std::uint64_t> firstUploadVersion = document.beginUpload();
    require(firstUploadVersion.has_value() && *firstUploadVersion == 1, "外部编辑文档首次修改后应启动第一版上传");
    document.markLocalFileChanged();
    require(document.state() == ExternalEditState::Uploading, "上传期间再次保存时应继续显示上传状态");
    require(document.completeUpload(*firstUploadVersion, {14, "2026-07-11 16:31:00", true}), "第一次外部编辑上传应完成");
    require(document.state() == ExternalEditState::PendingUpload, "旧版本上传成功后，较新的保存版本应仍等待上传");

    const std::optional<std::uint64_t> secondUploadVersion = document.beginUpload();
    require(secondUploadVersion.has_value() && *secondUploadVersion == 2, "第二次外部编辑上传应使用最新版本");
    require(document.completeUpload(*secondUploadVersion, {15, "2026-07-11 16:32:00", true}), "第二次外部编辑上传应完成");
    require(document.state() == ExternalEditState::EditingClean, "最新版本上传成功后，文档应处于无修改状态");

    document.markLocalFileChanged();
    const std::optional<std::uint64_t> failedUploadVersion = document.beginUpload();
    require(failedUploadVersion.has_value(), "外部编辑文档修改后应启动可重试的上传");
    require(document.failUpload(*failedUploadVersion), "当前上传版本应接受失败结果");
    require(document.state() == ExternalEditState::UploadFailed && document.hasPendingUpload(), "外部编辑上传失败时应保留待上传的本地内容");
    document.markConflict();
    require(!document.beginUpload().has_value(), "外部编辑文档发生冲突时应暂停自动上传");
    document.resolveConflictForOverwrite();
    require(document.beginUpload().has_value(), "用户明确选择覆盖后应允许再次上传");

    cacheResult = cache.removeEntry(firstEntry);
    require(cacheResult.success, "应能安全删除已清理的外部编辑缓存条目");
    require(!std::filesystem::exists(firstEntry.directory), "外部编辑缓存目录删除后应不存在");
    std::filesystem::remove_all(tempRoot);
}

void checkTransferJob()
{
    TransferJob job;
    job.id = "job-1";
    job.name = "upload.txt";
    job.direction = TransferDirection::Upload;
    job.status = TransferStatus::Running;
    job.localPath = "C:/tmp/upload.txt";
    job.remotePath = "/home/testuser/remote_test/upload.txt";
    job.totalBytes = 200;
    job.transferredBytes = 50;

    require(toString(job.direction) == "upload", "传输方向文本不符");
    require(toString(job.status) == "running", "传输状态文本不符");
    require(progressPercent(job) == 25, "传输进度应为 25%");

    job.transferredBytes = 300;
    require(progressPercent(job) == 100, "传输进度上限应为 100%");

    job.totalBytes = -1;
    require(progressPercent(job) == 0, "传输大小未知时应显示 0%");

    TransferJob download;
    download.id = "job-2";
    download.name = "readme.txt";
    download.direction = TransferDirection::Download;
    download.status = TransferStatus::Pending;
    download.localPath = "C:/tmp/readme.txt";
    download.remotePath = "/home/testuser/remote_test/readme.txt";
    download.totalBytes = 80;
    download.transferredBytes = 40;

    require(toString(download.direction) == "download", "下载方向文本不符");
    require(toString(download.status) == "pending", "等待中状态文本不符");
    require(progressPercent(download) == 50, "下载进度应为 50%");

    download.status = TransferStatus::Completed;
    require(toString(download.status) == "completed", "已完成状态文本不符");
    download.status = TransferStatus::Failed;
    require(toString(download.status) == "failed", "失败状态文本不符");
    download.status = TransferStatus::Canceled;
    require(toString(download.status) == "canceled", "已取消状态文本不符");
    download.status = TransferStatus::Canceling;
    require(toString(download.status) == "canceling", "正在取消状态文本不符");
    download.kind = TransferJobKind::Directory;
    require(toString(download.kind) == "directory", "目录任务类型文本不符");
    download.kind = TransferJobKind::DirectoryReplacement;
    require(toString(download.kind) == "directory-replacement", "目录覆盖任务类型文本不符");
    download.kind = TransferJobKind::DirectoryEntry;
    require(toString(download.kind) == "directory-entry", "目录子项目任务类型文本不符");
    download.kind = TransferJobKind::File;
    require(toString(download.kind) == "file", "文件任务类型文本不符");

    download.transferredBytes = -10;
    require(progressPercent(download) == 0, "负数传输进度应按 0% 处理");
}

void checkTransferQueueAndManager()
{
    SiteProfile profile;
    profile.name = "fake";
    profile.protocol = RemoteProtocol::Sftp;
    profile.host = "fake-host";
    profile.port = 22;
    profile.username = "testuser";
    profile.defaultRemotePath = "/home/testuser/remote_test";

    FakeRemoteFileSystem remote;
    RemoteOperationResult result = remote.connect(profile);
    require(result.success, "传输管理器的模拟远程后端应能连接");

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "dirbridge-core-checks";
    std::filesystem::create_directories(tempRoot);
    const std::filesystem::path uploadSource = tempRoot / "queued-upload.txt";
    {
        std::ofstream output(uploadSource, std::ios::binary | std::ios::trunc);
        output << "queued upload\n";
    }

    TransferQueue queue;
    TransferJob canceled;
    canceled.id = "cancel-me";
    canceled.name = "cancel.txt";
    canceled.status = TransferStatus::Pending;
    queue.enqueue(canceled);
    require(queue.cancel(canceled.id, "user canceled"), "应支持取消等待中的任务");
    require(queue.find(canceled.id)->status == TransferStatus::Canceled, "已取消任务的状态不符");
    require(queue.find(canceled.id)->errorMessage == "user canceled", "取消任务后应保留取消原因");

    TransferJob upload;
    upload.id = "queued-upload";
    upload.name = "queued-upload.txt";
    upload.direction = TransferDirection::Upload;
    upload.status = TransferStatus::Pending;
    upload.localPath = uploadSource.string();
    upload.remotePath = "/home/testuser/remote_test/queued-upload.txt";
    upload.totalBytes = static_cast<std::int64_t>(std::filesystem::file_size(uploadSource));
    queue.enqueue(upload);

    TransferJob downloadMissing;
    downloadMissing.id = "missing-download";
    downloadMissing.name = "missing.txt";
    downloadMissing.direction = TransferDirection::Download;
    downloadMissing.status = TransferStatus::Pending;
    downloadMissing.remotePath = "/home/testuser/remote_test/missing.txt";
    downloadMissing.localPath = (tempRoot / "missing.txt").string();
    queue.enqueue(downloadMissing);

    int notifications = 0;
    int progressNotifications = 0;
    TransferManager manager(remote, queue);
    manager.setConcurrencyLimit(0);
    manager.setQueueChangedCallback([&notifications]() {
        ++notifications;
    });
    manager.setProgressCallback([&progressNotifications](const TransferJob &, std::int64_t transferredBytes, std::int64_t totalBytes) {
        if (totalBytes >= 0 && transferredBytes >= 0)
        {
            ++progressNotifications;
        }
        return true;
    });
    manager.processPending();

    const TransferJob *finishedUpload = queue.find(upload.id);
    require(finishedUpload != nullptr, "队列历史应保留已入队的上传任务");
    require(finishedUpload->status == TransferStatus::Completed, "已入队的上传任务应完成");
    require(progressPercent(*finishedUpload) == 100, "上传完成后应显示 100%");

    const TransferJob *failedDownload = queue.find(downloadMissing.id);
    require(failedDownload != nullptr, "队列历史应保留失败的下载任务");
    require(failedDownload->status == TransferStatus::Failed, "下载不存在的文件应失败");
    require(!failedDownload->errorMessage.empty(), "下载失败时应保留错误消息");
    require(notifications >= 4, "任务开始运行及结束时，传输管理器都应发送状态通知");
    require(progressNotifications > 0, "传输管理器应转发传输进度");

    const TransferJob *retryJob = queue.retry(downloadMissing.id, "retry-missing-download");
    require(retryJob != nullptr, "失败的任务应可以重试");
    require(retryJob->status == TransferStatus::Pending, "重试任务应处于等待中状态");
    require(retryJob->remotePath == downloadMissing.remotePath, "重试任务应保留远程路径");
    require(retryJob->localPath == downloadMissing.localPath, "重试任务应保留本地路径");
    require(retryJob->sessionId == downloadMissing.sessionId, "重试任务应保留会话标识");
    require(queue.retry(upload.id, "retry-completed-upload") == nullptr, "已完成任务应禁止重试");

    TransferQueue aggregateQueue;
    TransferJob directoryParent;
    directoryParent.id = "directory-parent";
    directoryParent.name = "folder";
    directoryParent.kind = TransferJobKind::Directory;
    directoryParent.status = TransferStatus::Pending;
    aggregateQueue.enqueue(directoryParent);
    TransferJob directoryChild = upload;
    directoryChild.id = "directory-child";
    directoryChild.parentId = directoryParent.id;
    directoryChild.status = TransferStatus::Pending;
    aggregateQueue.enqueue(directoryChild);
    TransferJob directoryEntry = directoryChild;
    directoryEntry.id = "directory-entry";
    directoryEntry.kind = TransferJobKind::DirectoryEntry;
    directoryEntry.parentId = directoryParent.id;
    aggregateQueue.enqueue(directoryEntry);
    TransferJob *nextAggregateJob = aggregateQueue.nextPending();
    require(nextAggregateJob != nullptr && nextAggregateJob->id == directoryChild.id, "目录父任务不应被选为可执行的传输任务");
    directoryParent.status = TransferStatus::Failed;
    aggregateQueue.update(directoryParent);
    require(aggregateQueue.retry(directoryParent.id, "retry-directory-parent") == nullptr, "目录父任务应禁止直接重试");
    directoryParent.status = TransferStatus::Running;
    aggregateQueue.update(directoryParent);
    directoryEntry.status = TransferStatus::Running;
    aggregateQueue.update(directoryEntry);
    require(aggregateQueue.runningCount() == 0, "目录父任务和仅用于显示的条目应跳过并发数统计");
    require(aggregateQueue.retry(directoryEntry.id, "retry-directory-entry") == nullptr,
        "仅用于显示的目录条目应禁止单独重试");
    require(aggregateQueue.cancel(directoryParent.id, "cancel directory transfer"), "应支持取消运行中的目录父任务");
    require(aggregateQueue.find(directoryParent.id)->status == TransferStatus::Canceled,
            "目录父任务没有传输线程，应立即进入已取消状态");
    require(aggregateQueue.clearFinished() == 1, "应支持清理已取消的目录父任务");
    require(aggregateQueue.find(directoryParent.id) == nullptr, "清理已结束任务时应移除已取消的目录父任务");
    require(aggregateQueue.find(directoryChild.id) != nullptr, "清理目录父任务时应保留未结束的子任务");

    TransferQueue externalQueue;
    TransferJob shellDownload;
    shellDownload.id = "shell-download";
    shellDownload.name = "readme.txt";
    shellDownload.direction = TransferDirection::Download;
    shellDownload.localPath = "Windows Shell";
    shellDownload.remotePath = "/home/testuser/remote_test/readme.txt";
    shellDownload.status = TransferStatus::Pending;
    shellDownload.externallyManaged = true;
    externalQueue.enqueue(shellDownload);
    require(externalQueue.nextPending() == nullptr,
        "由 Windows Shell 管理的下载应跳过普通传输队列的执行流程");
    shellDownload.status = TransferStatus::Failed;
    externalQueue.update(shellDownload);
    require(externalQueue.retry(shellDownload.id, "retry-shell-download") == nullptr,
        "缺少 Windows 目标位置时应禁止重试由 Shell 管理的下载");

    const std::size_t removed = queue.clearFinished();
    require(removed >= 3, "清理已结束任务时应移除已完成、失败和已取消的任务");
    require(queue.find(upload.id) == nullptr, "清理已结束任务时应移除已完成的上传任务");
    require(queue.find(canceled.id) == nullptr, "清理已结束任务时应移除已取消的任务");
    require(queue.find(downloadMissing.id) == nullptr, "清理已结束任务时应移除失败的下载任务");

    TransferQueue cancelingQueue;
    TransferJob cancelingUpload;
    cancelingUpload.id = "cancel-running-upload";
    cancelingUpload.name = "cancel-running-upload.txt";
    cancelingUpload.direction = TransferDirection::Upload;
    cancelingUpload.status = TransferStatus::Pending;
    cancelingUpload.localPath = uploadSource.string();
    cancelingUpload.remotePath = "/home/testuser/remote_test/cancel-running-upload.txt";
    cancelingQueue.enqueue(cancelingUpload);

    TransferManager cancelingManager(remote, cancelingQueue);
    cancelingManager.setQueueChangedCallback([&cancelingQueue]() {
        TransferJob *job = cancelingQueue.find("cancel-running-upload");
        if (job != nullptr && job->status == TransferStatus::Running)
        {
            cancelingQueue.cancel(job->id, "cancel requested while running");
        }
    });
    cancelingManager.processPending();
    const TransferJob *canceledRunningJob = cancelingQueue.find(cancelingUpload.id);
    require(canceledRunningJob != nullptr, "运行中被取消的任务应保留在队列中");
    require(canceledRunningJob->status == TransferStatus::Canceled, "运行中的任务取消后应进入已取消状态");
    require(canceledRunningJob->errorMessage == "cancel requested while running", "取消运行中的任务时应保留取消原因");

    TransferQueue missingSessionQueue;
    TransferJob missingSessionJob;
    missingSessionJob.id = "missing-session";
    missingSessionJob.name = "missing-session.txt";
    missingSessionJob.direction = TransferDirection::Download;
    missingSessionJob.status = TransferStatus::Pending;
    missingSessionJob.remotePath = "/home/testuser/remote_test/missing-session.txt";
    missingSessionJob.localPath = (tempRoot / "missing-session.txt").string();
    missingSessionQueue.enqueue(missingSessionJob);
    TransferManager missingSessionManager([](const TransferJob &) -> RemoteFileSystem * {
        return nullptr;
    }, missingSessionQueue);
    missingSessionManager.processPending();
    const TransferJob *failedMissingSessionJob = missingSessionQueue.find(missingSessionJob.id);
    require(failedMissingSessionJob != nullptr, "缺少会话的任务应保留在队列中");
    require(failedMissingSessionJob->status == TransferStatus::Failed, "缺少远程会话时任务应失败");
    require(failedMissingSessionJob->errorMessage == "remote session is not available", "缺少会话时的错误消息不符");
}

void checkSiteProfileAndSettingsStore()
{
    const nlohmann::json legacySiteJson = {
        {"id", "legacy-site"},
        {"name", "Legacy Site"},
        {"protocol", "sftp"},
        {"host", "legacy.example.test"},
        {"port", 22},
        {"username", "tester"},
        {"password", "legacy-secret"},
        {"defaultRemotePath", "/remote"},
        {"encoding", "UTF-8"}
    };
    const SiteProfile legacySite = legacySiteJson.get<SiteProfile>();
    require(legacySite.group.empty(), "加载未分组的旧版站点时，分组应为空");
    require(legacySite.password == "legacy-secret", "应能加载旧版站点的明文密码");
    require(legacySite.fileTreeVisible, "旧版站点默认应显示文件树");
    require(!legacySite.sshRsaHostKeyCompatibility, "旧版站点默认应关闭 ssh-rsa 兼容选项");

    SiteProfile groupedSite = legacySite;
    groupedSite.id = "grouped-site";
    groupedSite.group = "生产";
    groupedSite.password = "stored-secret";
    groupedSite.fileTreeVisible = false;
    groupedSite.sshRsaHostKeyCompatibility = true;
    nlohmann::json groupedJson = groupedSite;
    require(groupedJson.value("group", "") == "生产", "序列化时应保存站点分组");
    require(!groupedJson.contains("password"), "序列化站点配置时应排除明文密码");
    require(groupedJson.value("passwordStorage", "") == passwordStorageScheme(), "序列化时应保存站点密码的存储方式");
    require(groupedJson.contains("passwordProtected"), "序列化时应保存受保护的站点密码");
    require(groupedJson.value("passwordProtected", "") != groupedSite.password, "受保护的密码应与明文密码不同");
    const SiteProfile roundTripSite = groupedJson.get<SiteProfile>();
    require(roundTripSite.group == "生产", "站点分组经序列化和反序列化后应保持一致");
    require(roundTripSite.password == groupedSite.password, "受保护的密码经序列化和反序列化后应保持一致");
    require(!roundTripSite.fileTreeVisible, "站点文件树的可见性经序列化和反序列化后应保持一致");
    require(roundTripSite.sshRsaHostKeyCompatibility, "站点的 ssh-rsa 兼容选项经序列化和反序列化后应保持一致");

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "dirbridge-settings-checks";
    std::filesystem::remove_all(tempRoot);
    std::filesystem::create_directories(tempRoot);

    SiteStore siteStore(tempRoot / "sites.json");
    const std::vector<std::string> storedGroups = {"生产", "空分组"};
    siteStore.save({groupedSite}, storedGroups);
    {
        std::ifstream savedSites(siteStore.path());
        const std::string savedText((std::istreambuf_iterator<char>(savedSites)), std::istreambuf_iterator<char>());
        require(savedText.find("stored-secret") == std::string::npos, "站点存储应避免写入明文密码");
        require(savedText.find("passwordProtected") != std::string::npos, "站点存储应写入受保护的密码");
    }
    const std::vector<SiteProfile> loadedSites = siteStore.load();
    require(loadedSites.size() == 1, "应能重新加载已保存的站点");
    require(loadedSites.front().group == "生产", "站点存储应保留站点分组");
    require(loadedSites.front().password == "stored-secret", "站点存储应能解密已保存的密码");
    require(!loadedSites.front().fileTreeVisible, "站点存储应保留文件树的可见性");
    const std::vector<std::string> loadedGroups = siteStore.loadGroups();
    require(loadedGroups == storedGroups, "站点存储应保留独立分组");

    nlohmann::json legacySites;
    legacySites["version"] = 1;
    legacySites["sites"] = std::vector<SiteProfile>{groupedSite};
    {
        std::ofstream output(siteStore.path(), std::ios::trunc);
        output << legacySites.dump(4);
    }
    require(siteStore.loadGroups().empty(), "旧版站点存储缺少分组时应加载空的分组列表");

    SettingsStore settingsStore(tempRoot / "settings.json");
    UserSettings emptySettings = settingsStore.load();
    require(emptySettings.recentSessions.empty(), "设置文件不存在时应加载默认设置");
    require(emptySettings.localFileTreeVisible, "设置文件不存在时应默认显示本地文件树");

    UserSettings settings;
    RecentSession recent;
    recent.siteId = groupedSite.id;
    recent.displayName = groupedSite.name;
    recent.lastRemotePath = "/remote/path";
    recent.lastOpenedAt = "2026-06-16T12:00:00";
    settings.recentSessions.push_back(recent);
    settings.localFileTreeVisible = false;
    settingsStore.save(settings);

    const UserSettings loadedSettings = settingsStore.load();
    require(loadedSettings.recentSessions.size() == 1, "应能从设置中重新加载最近会话");
    require(loadedSettings.recentSessions.front().siteId == groupedSite.id, "最近会话的站点标识不符");
    require(loadedSettings.recentSessions.front().lastRemotePath == "/remote/path", "最近会话的路径不符");
    require(!loadedSettings.localFileTreeVisible, "设置应保留本地文件树的可见性");

    const std::filesystem::path legacySettingsPath = tempRoot / "legacy-settings.json";
    {
        std::ofstream output(legacySettingsPath, std::ios::trunc);
        output << R"({"version":1,"recentSessions":[]})";
    }
    require(SettingsStore(legacySettingsPath).load().localFileTreeVisible,
        "旧版设置缺少本地文件树可见性时，应默认显示");
}
}

int main()
{
    try
    {
        checkFakeRemoteFileSystem();
        checkFileReplacement();
        checkDirectoryReplacement();
        checkExternalEditDocumentAndFileCache();
        checkTransferJob();
        checkTransferQueueAndManager();
        checkSiteProfileAndSettingsStore();
    }
    catch (const std::exception &error)
    {
        std::cerr << "DirBridge 核心检查失败。 " << error.what() << '\n';
        return 1;
    }

    std::cout << "DirBridge 核心检查通过\n";
    return 0;
}

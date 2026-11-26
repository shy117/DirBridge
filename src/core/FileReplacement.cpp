#include "core/FileReplacement.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

namespace
{
std::string normalizeRemotePath(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    if (path.empty() || path.front() != '/')
    {
        path.insert(path.begin(), '/');
    }
    while (path.size() > 1 && path.back() == '/')
    {
        path.pop_back();
    }
    return path;
}

std::string remoteParentPath(const std::string &path)
{
    const std::string normalized = normalizeRemotePath(path);
    const std::size_t slashIndex = normalized.find_last_of('/');
    return slashIndex == 0 ? "/" : normalized.substr(0, slashIndex);
}

std::string remoteBaseName(const std::string &path)
{
    const std::string normalized = normalizeRemotePath(path);
    return normalized == "/" ? std::string() : normalized.substr(normalized.find_last_of('/') + 1);
}

std::string joinRemotePath(const std::string &parent, const std::string &name)
{
    return parent == "/" ? "/" + name : parent + "/" + name;
}

std::string transactionToken()
{
    static std::atomic_uint64_t sequence{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    std::ostringstream stream;
    stream << std::hex << now << '-' << sequence.fetch_add(1, std::memory_order_relaxed);
    return stream.str();
}

std::string uniqueRemoteArtifactPath(
    const std::string &parent,
    const std::string &role,
    const std::set<std::string> &existingNames,
    bool hidden = true)
{
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        const std::string name = (hidden ? ".dirbridge-" : "dirbridge-") + role + '-' + transactionToken() + ".tmp";
        if (existingNames.find(name) == existingNames.end())
        {
            return joinRemotePath(parent, name);
        }
    }
    return {};
}

bool containsRemotePath(const std::vector<FileItem> &items, const std::string &path)
{
    const std::string normalized = normalizeRemotePath(path);
    return std::any_of(items.begin(), items.end(), [&normalized](const FileItem &item) {
        return normalizeRemotePath(item.path) == normalized;
    });
}

std::optional<int> remoteFilePermissionMode(const std::string &permissions)
{
    constexpr char symbols[] = "rwxrwxrwx";
    if (permissions.size() < sizeof(symbols) || permissions.front() != '-')
    {
        return std::nullopt;
    }

    int mode = 0;
    for (std::size_t index = 0; index < sizeof(symbols) - 1; ++index)
    {
        const char bit = permissions[index + 1];
        if (bit == symbols[index])
        {
            mode |= 0400 >> index;
        }
        else if (bit != '-')
        {
            return std::nullopt;
        }
    }
    return mode;
}

const FileItem *findRemoteItem(const std::vector<FileItem> &items, const std::string &normalizedPath)
{
    const auto found = std::find_if(items.begin(), items.end(), [&](const FileItem &item) {
        return normalizeRemotePath(item.path) == normalizedPath;
    });
    return found == items.end() ? nullptr : &*found;
}

RemoteOperationResult renameRemoteFileToFreePath(
    RemoteFileSystem &remoteFileSystem,
    const std::string &source,
    const std::string &target)
{
    // FTP 和 SFTP 后端的重命名可能覆盖目标。先检查目标，避免覆盖已经可见的新项目。
    try
    {
        if (containsRemotePath(remoteFileSystem.listDirectory(remoteParentPath(target)), target))
        {
            return {false, "目标路径已被其他文件或目录占用，路径为 " + target};
        }
    }
    catch (const std::exception &error)
    {
        return {false, "无法确认目标路径是否可用，路径为 " + target + "。 " + error.what()};
    }
    return remoteFileSystem.rename(source, target);
}

RemoteOperationResult setRemoteFilePermissions(
    RemoteFileSystem &remoteFileSystem,
    const std::string &path,
    int mode)
{
    const RemoteOperationResult result = remoteFileSystem.setPermissions(path, mode);
    if (result.success)
    {
        return result;
    }

    // 服务器可能不支持更改权限，但文件现有权限已经符合要求。
    try
    {
        const std::vector<FileItem> items = remoteFileSystem.listDirectory(remoteParentPath(path));
        const FileItem *item = findRemoteItem(items, path);
        if (item != nullptr && item->type == FileItemType::File
            && remoteFilePermissionMode(item->permissions) == mode)
        {
            return {true, "文件权限已符合要求"};
        }
    }
    catch (const std::exception &)
    {
        // 读取失败时由调用方按权限设置失败处理。
    }
    return result;
}

RemoteOperationResult cleanupRemoteFile(RemoteFileSystem &remoteFileSystem, const std::string &path)
{
    try
    {
        if (!containsRemotePath(remoteFileSystem.listDirectory(remoteParentPath(path)), path))
        {
            return {true, "远程临时文件已不存在"};
        }
    }
    catch (...)
    {
    }
    return remoteFileSystem.removeFile(path);
}

RemoteOperationResult cleanupRemoteTree(RemoteFileSystem &remoteFileSystem, const std::string &path)
{
    std::vector<FileItem> parentItems;
    try
    {
        parentItems = remoteFileSystem.listDirectory(remoteParentPath(path));
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法检查远程临时目录 ") + path + "。 " + error.what()};
    }

    const std::string normalized = normalizeRemotePath(path);
    const auto artifact = std::find_if(parentItems.begin(), parentItems.end(), [&normalized](const FileItem &item) {
        return normalizeRemotePath(item.path) == normalized;
    });
    if (artifact == parentItems.end())
    {
        return {true, "远程临时目录已不存在"};
    }
    if (artifact->type != FileItemType::Directory)
    {
        return remoteFileSystem.removeFile(path);
    }

    std::vector<FileItem> children;
    try
    {
        children = remoteFileSystem.listDirectory(path);
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法列出远程临时目录中的内容，目录为 ") + path + "。 " + error.what()};
    }

    for (const FileItem &child : children)
    {
        const RemoteOperationResult childResult = child.type == FileItemType::Directory
            ? cleanupRemoteTree(remoteFileSystem, child.path)
            : remoteFileSystem.removeFile(child.path);
        if (!childResult.success)
        {
            return {false, "清理远程临时目录中的项目失败，路径为 " + child.path + "。 " + childResult.message};
        }
    }
    return remoteFileSystem.removeDirectory(path);
}

std::string localPathText(const std::filesystem::path &path)
{
    return path.u8string();
}

std::filesystem::path uniqueLocalArtifactPath(
    const std::filesystem::path &parent,
    const std::string &role)
{
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        const std::filesystem::path candidate = parent
            / std::filesystem::u8path(".dirbridge-" + role + '-' + transactionToken() + ".tmp");
        std::error_code error;
        if (!std::filesystem::exists(candidate, error) && !error)
        {
            return candidate;
        }
    }
    return {};
}

RemoteOperationResult cleanupLocalFile(const std::filesystem::path &path)
{
    std::error_code error;
    if (!std::filesystem::exists(path, error))
    {
        return error
            ? RemoteOperationResult{false, "无法检查本地临时文件 " + localPathText(path) + "。 " + error.message()}
            : RemoteOperationResult{true, "本地临时文件已不存在"};
    }
    if (!std::filesystem::remove(path, error) || error)
    {
        return {false, "删除本地临时文件失败，路径为 " + localPathText(path) + "。 " + error.message()};
    }
    return {true, "已删除本地临时文件"};
}

RemoteOperationResult cleanupLocalTree(const std::filesystem::path &path)
{
    std::error_code error;
    if (!std::filesystem::exists(path, error))
    {
        return error
            ? RemoteOperationResult{false, "无法检查本地临时目录 "
                    + localPathText(path) + "。 " + error.message()}
            : RemoteOperationResult{true, "本地临时目录已不存在"};
    }
    std::filesystem::remove_all(path, error);
    if (error)
    {
        return {false, "删除本地临时目录失败，路径为 "
                + localPathText(path) + "。 " + error.message()};
    }
    return {true, "已删除本地临时目录"};
}

bool isValidRemoteChildName(const std::string &name)
{
    return !name.empty()
        && name != "."
        && name != ".."
        && name.find('/') == std::string::npos
        && name.find('\\') == std::string::npos;
}
}

namespace file_replacement
{
RemoteOperationResult uploadFileReplacing(
    RemoteFileSystem &remoteFileSystem,
    const std::string &localPath,
    const std::string &remotePath,
    TransferProgressCallback progress)
{
    const std::string normalizedTarget = normalizeRemotePath(remotePath);
    const std::string parent = remoteParentPath(normalizedTarget);
    const std::string targetName = remoteBaseName(normalizedTarget);
    if (targetName.empty())
    {
        return {false, "远程覆盖目标必须是文件"};
    }

    std::vector<FileItem> siblings;
    try
    {
        siblings = remoteFileSystem.listDirectory(parent);
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法检查远程覆盖目标。 ") + error.what()};
    }

    const FileItem *target = findRemoteItem(siblings, normalizedTarget);
    if (target == nullptr)
    {
        return {false, "远程覆盖目标不存在，路径为 " + normalizedTarget};
    }
    if (target->type != FileItemType::File)
    {
        return {false, "远程覆盖目标必须是普通文件，路径为 " + normalizedTarget};
    }
    const std::optional<int> targetMode = remoteFilePermissionMode(target->permissions);
    if (!targetMode)
    {
        return {false, "无法确认远程文件的原权限，路径为 " + normalizedTarget};
    }

    std::set<std::string> existingNames;
    for (const FileItem &item : siblings)
    {
        existingNames.insert(item.name);
    }
    // 某些 FTP 服务器的目录列表不包含以点开头的文件，权限回查需要能列出临时文件。
    const std::string temporaryPath = uniqueRemoteArtifactPath(parent, "upload", existingNames, false);
    const std::string backupPath = uniqueRemoteArtifactPath(parent, "backup", existingNames);
    if (temporaryPath.empty() || backupPath.empty() || temporaryPath == backupPath)
    {
        return {false, "无法为远程文件分配唯一的临时路径和备份路径"};
    }

    const RemoteOperationResult uploadResult = remoteFileSystem.uploadFile(localPath, temporaryPath, std::move(progress));
    if (!uploadResult.success)
    {
        const RemoteOperationResult cleanupResult = cleanupRemoteFile(remoteFileSystem, temporaryPath);
        std::string message = "上传到远程临时文件失败，路径为 " + temporaryPath + "。 " + uploadResult.message;
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + temporaryPath + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult permissionsResult = setRemoteFilePermissions(remoteFileSystem, temporaryPath, *targetMode);
    if (!permissionsResult.success)
    {
        const RemoteOperationResult cleanupResult = remoteFileSystem.removeFile(temporaryPath);
        std::string message = "保留远程文件原权限失败，路径为 " + normalizedTarget + "。 "
            + permissionsResult.message;
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + temporaryPath + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult backupResult = remoteFileSystem.rename(normalizedTarget, backupPath);
    if (!backupResult.success)
    {
        const RemoteOperationResult cleanupResult = cleanupRemoteFile(remoteFileSystem, temporaryPath);
        std::string message = "备份原远程文件失败，备份路径为 " + backupPath + "。 " + backupResult.message;
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + temporaryPath + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult replaceResult = renameRemoteFileToFreePath(remoteFileSystem, temporaryPath, normalizedTarget);
    if (!replaceResult.success)
    {
        const RemoteOperationResult restoreResult = renameRemoteFileToFreePath(remoteFileSystem, backupPath, normalizedTarget);
        const RemoteOperationResult cleanupResult = cleanupRemoteFile(remoteFileSystem, temporaryPath);
        std::string message;
        if (restoreResult.success)
        {
            message = "覆盖远程文件失败，已从备份恢复原文件，备份路径为 " + backupPath + "。 " + replaceResult.message;
        }
        else
        {
            message = "覆盖远程文件失败，且无法从备份恢复原文件，备份路径为 " + backupPath
                + "。 " + restoreResult.message + "。覆盖错误详情为 " + replaceResult.message;
        }
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + temporaryPath + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult cleanupResult = remoteFileSystem.removeFile(backupPath);
    if (!cleanupResult.success)
    {
        return {false, "已覆盖远程文件，清理备份失败，备份路径为 " + backupPath + "。 " + cleanupResult.message};
    }
    return {true, "已安全覆盖远程文件"};
}

RemoteOperationResult moveFileReplacing(
    RemoteFileSystem &remoteFileSystem,
    const std::string &sourcePath,
    const std::string &targetPath)
{
    const std::string source = normalizeRemotePath(sourcePath);
    const std::string target = normalizeRemotePath(targetPath);
    if (source == target || source == "/" || target == "/")
    {
        return {false, "移动覆盖需要两个不同的远程文件路径"};
    }

    const std::string targetParent = remoteParentPath(target);
    const std::string sourceParent = remoteParentPath(source);
    std::vector<FileItem> targetItems;
    std::vector<FileItem> sourceItems;
    try
    {
        targetItems = remoteFileSystem.listDirectory(targetParent);
        sourceItems = remoteFileSystem.listDirectory(sourceParent);
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法检查远程移动覆盖的源文件或目标文件。 ") + error.what()};
    }

    const FileItem *sourceItem = findRemoteItem(sourceItems, source);
    const FileItem *targetItem = findRemoteItem(targetItems, target);
    if (sourceItem == nullptr || sourceItem->type != FileItemType::File
        || targetItem == nullptr || targetItem->type != FileItemType::File)
    {
        return {false, "移动覆盖的源和目标都必须是已存在的普通文件"};
    }

    const std::optional<int> sourceMode = remoteFilePermissionMode(sourceItem->permissions);
    const std::optional<int> targetMode = remoteFilePermissionMode(targetItem->permissions);
    if (!sourceMode || !targetMode)
    {
        return {false, "无法确认远程源文件或目标文件的原权限"};
    }

    std::set<std::string> existingNames;
    for (const FileItem &item : targetItems)
    {
        existingNames.insert(item.name);
    }
    const std::string backup = uniqueRemoteArtifactPath(targetParent, "backup", existingNames);
    existingNames.clear();
    for (const FileItem &item : sourceItems)
    {
        existingNames.insert(item.name);
    }
    const std::string stagedSource = uniqueRemoteArtifactPath(sourceParent, "move", existingNames, false);
    if (backup.empty() || stagedSource.empty())
    {
        return {false, "无法为远程移动覆盖分配唯一的临时路径和备份路径"};
    }

    const RemoteOperationResult stageResult = renameRemoteFileToFreePath(remoteFileSystem, source, stagedSource);
    if (!stageResult.success)
    {
        return {false, "暂存远程源文件失败，暂存路径为 " + stagedSource + "。 " + stageResult.message};
    }

    const auto restoreSource = [&](std::string &message) {
        if (sourceMode != targetMode)
        {
            const RemoteOperationResult restoreMode = setRemoteFilePermissions(remoteFileSystem, stagedSource, *sourceMode);
            if (!restoreMode.success)
            {
                message += "。无法恢复源文件原权限，暂存文件位于 " + stagedSource + "。 " + restoreMode.message;
                return;
            }
        }
        const RemoteOperationResult restored = renameRemoteFileToFreePath(remoteFileSystem, stagedSource, source);
        if (!restored.success)
        {
            message += "。无法恢复源文件，暂存文件位于 " + stagedSource + "。 " + restored.message;
        }
    };

    if (sourceMode != targetMode)
    {
        const RemoteOperationResult permissions = setRemoteFilePermissions(remoteFileSystem, stagedSource, *targetMode);
        if (!permissions.success)
        {
            std::string message = "保留目标文件原权限失败。 " + permissions.message;
            restoreSource(message);
            return {false, message};
        }
    }

    const RemoteOperationResult backupResult = renameRemoteFileToFreePath(remoteFileSystem, target, backup);
    if (!backupResult.success)
    {
        std::string message = "备份原远程文件失败，备份路径为 " + backup + "。 " + backupResult.message;
        restoreSource(message);
        return {false, message};
    }

    const RemoteOperationResult moveResult = renameRemoteFileToFreePath(remoteFileSystem, stagedSource, target);
    if (!moveResult.success)
    {
        std::string message = "移动暂存文件到目标路径失败。 " + moveResult.message;
        const RemoteOperationResult restoreTarget = renameRemoteFileToFreePath(remoteFileSystem, backup, target);
        if (!restoreTarget.success)
        {
            message += "。无法恢复原目标文件，备份位于 " + backup + "。 " + restoreTarget.message;
        }
        else
        {
            message += "。已从备份恢复原目标文件";
        }
        restoreSource(message);
        return {false, message};
    }

    const RemoteOperationResult cleanupResult = remoteFileSystem.removeFile(backup);
    if (!cleanupResult.success)
    {
        return {false, "已移动并覆盖远程文件，清理备份失败，备份路径为 " + backup + "。 " + cleanupResult.message};
    }
    return {true, "已移动并覆盖远程文件"};
}

RemoteOperationResult uploadDirectoryReplacing(
    RemoteFileSystem &remoteFileSystem,
    const std::string &localDirectoryPath,
    const std::string &remoteDirectoryPath,
    TransferProgressCallback progress,
    DirectoryEntryProgressCallback entryProgress)
{
    const std::filesystem::path sourcePath = std::filesystem::u8path(localDirectoryPath);
    std::error_code localError;
    const std::filesystem::file_status sourceStatus = std::filesystem::symlink_status(sourcePath, localError);
    if (localError || !std::filesystem::is_directory(sourceStatus))
    {
        return {false, "用于覆盖的本地源必须是普通目录，路径为 " + localDirectoryPath};
    }

    struct LocalEntry
    {
        std::filesystem::path path;
        std::string relativePath;
        bool directory = false;
        std::int64_t size = 0;
    };

    std::vector<LocalEntry> localEntries;
    std::int64_t totalBytes = 0;
    std::filesystem::recursive_directory_iterator iterator(sourcePath, localError);
    const std::filesystem::recursive_directory_iterator end;
    while (!localError && iterator != end)
    {
        const std::filesystem::path entryPath = iterator->path();
        const std::filesystem::file_status entryStatus = std::filesystem::symlink_status(entryPath, localError);
        if (localError)
        {
            break;
        }
        if (std::filesystem::is_symlink(entryStatus))
        {
            return {false, "覆盖目录时不支持符号链接，路径为 " + localPathText(entryPath)};
        }

        LocalEntry entry;
        entry.path = entryPath;
        entry.relativePath = std::filesystem::relative(entryPath, sourcePath, localError).generic_u8string();
        if (localError)
        {
            break;
        }
        entry.directory = std::filesystem::is_directory(entryStatus);
        if (!entry.directory)
        {
            if (!std::filesystem::is_regular_file(entryStatus))
            {
                return {false, "不支持的本地目录项目，路径为 " + localPathText(entryPath)};
            }
            const std::uintmax_t size = std::filesystem::file_size(entryPath, localError);
            if (localError || size > static_cast<std::uintmax_t>(std::numeric_limits<std::int64_t>::max()))
            {
                break;
            }
            entry.size = static_cast<std::int64_t>(size);
            if (entry.size > std::numeric_limits<std::int64_t>::max() - totalBytes)
            {
                return {false, "本地源目录总大小超出进度统计范围，路径为 " + localDirectoryPath};
            }
            totalBytes += entry.size;
        }
        localEntries.push_back(std::move(entry));
        iterator.increment(localError);
    }
    if (localError)
    {
        return {false, "无法检查用于覆盖的本地源目录 " + localDirectoryPath + "。 " + localError.message()};
    }

    const std::string normalizedTarget = normalizeRemotePath(remoteDirectoryPath);
    const std::string parent = remoteParentPath(normalizedTarget);
    const std::string targetName = remoteBaseName(normalizedTarget);
    if (targetName.empty())
    {
        return {false, "远程覆盖目标不能是根目录"};
    }

    std::vector<FileItem> siblings;
    try
    {
        siblings = remoteFileSystem.listDirectory(parent);
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法检查远程覆盖目标目录。 ") + error.what()};
    }
    const auto target = std::find_if(siblings.begin(), siblings.end(), [&normalizedTarget](const FileItem &item) {
        return normalizeRemotePath(item.path) == normalizedTarget;
    });
    if (target == siblings.end())
    {
        return {false, "远程覆盖目标目录不存在，路径为 " + normalizedTarget};
    }
    if (target->type != FileItemType::Directory)
    {
        return {false, "远程覆盖目标必须是目录，路径为 " + normalizedTarget};
    }

    std::set<std::string> existingNames;
    for (const FileItem &item : siblings)
    {
        existingNames.insert(item.name);
    }
    const std::string temporaryPath = uniqueRemoteArtifactPath(parent, "upload-directory", existingNames);
    const std::string backupPath = uniqueRemoteArtifactPath(parent, "backup-directory", existingNames);
    if (temporaryPath.empty() || backupPath.empty() || temporaryPath == backupPath)
    {
        return {false, "无法为远程目录分配唯一的临时路径和备份路径"};
    }

    const RemoteOperationResult createTemporaryResult = remoteFileSystem.createDirectory(temporaryPath);
    if (!createTemporaryResult.success)
    {
        return {false, "创建远程临时目录失败，路径为 " + temporaryPath + "。 " + createTemporaryResult.message};
    }

    const auto failAndCleanTemporary = [&](const std::string &message) {
        const RemoteOperationResult cleanupResult = cleanupRemoteTree(remoteFileSystem, temporaryPath);
        return cleanupResult.success
            ? RemoteOperationResult{false, message}
            : RemoteOperationResult{false, message + "。清理临时目录失败，路径为 "
                    + temporaryPath + "。 " + cleanupResult.message};
    };

    if (entryProgress)
    {
        for (const LocalEntry &entry : localEntries)
        {
            if (!entry.directory)
            {
                entryProgress(
                    entry.relativePath,
                    0,
                    entry.size,
                    DirectoryEntryTransferState::Pending);
            }
        }
    }

    std::int64_t completedBytes = 0;
    const auto notifyProgress = [&](std::int64_t transferredBytes) {
        return progress ? progress(transferredBytes, totalBytes) : true;
    };
    if (!notifyProgress(0))
    {
        return failAndCleanTemporary("上传前已取消覆盖远程目录");
    }

    for (const LocalEntry &entry : localEntries)
    {
        if (!notifyProgress(completedBytes))
        {
            return failAndCleanTemporary("上传过程中已取消覆盖远程目录");
        }
        const std::string remoteEntryPath = joinRemotePath(temporaryPath, entry.relativePath);
        if (entry.directory)
        {
            const RemoteOperationResult createResult = remoteFileSystem.createDirectory(remoteEntryPath);
            if (!createResult.success)
            {
                return failAndCleanTemporary(
                    "创建远程临时子目录失败，路径为 " + remoteEntryPath + "。 " + createResult.message);
            }
            continue;
        }

        if (entryProgress)
        {
            entryProgress(entry.relativePath, 0, entry.size, DirectoryEntryTransferState::Running);
        }
        auto lastEntryProgressAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);
        std::int64_t lastEntryBytes = 0;

        const RemoteOperationResult uploadResult = remoteFileSystem.uploadFile(
            localPathText(entry.path),
            remoteEntryPath,
            [&](std::int64_t fileBytes, std::int64_t) {
                const std::int64_t normalizedFileBytes = std::max<std::int64_t>(0, fileBytes);
                const auto now = std::chrono::steady_clock::now();
                if (entryProgress
                    && (normalizedFileBytes >= entry.size
                        || std::chrono::duration_cast<std::chrono::milliseconds>(now - lastEntryProgressAt).count() >= 100))
                {
                    entryProgress(
                        entry.relativePath,
                        normalizedFileBytes,
                        entry.size,
                        DirectoryEntryTransferState::Running);
                    lastEntryProgressAt = now;
                    lastEntryBytes = normalizedFileBytes;
                }
                return notifyProgress(completedBytes + normalizedFileBytes);
            });
        if (!uploadResult.success)
        {
            if (entryProgress)
            {
                entryProgress(
                    entry.relativePath,
                    lastEntryBytes,
                    entry.size,
                    DirectoryEntryTransferState::Failed);
            }
            return failAndCleanTemporary(
                "上传文件到远程临时目录失败，文件路径为 " + remoteEntryPath + "。 " + uploadResult.message);
        }
        if (entryProgress)
        {
            entryProgress(entry.relativePath, entry.size, entry.size, DirectoryEntryTransferState::Completed);
        }
        completedBytes += entry.size;
    }
    if (!notifyProgress(totalBytes))
    {
        return failAndCleanTemporary("上传完成后已取消覆盖远程目录");
    }

    const RemoteOperationResult backupResult = remoteFileSystem.rename(normalizedTarget, backupPath);
    if (!backupResult.success)
    {
        return failAndCleanTemporary(
            "备份原远程目录失败，备份路径为 " + backupPath + "。 " + backupResult.message);
    }

    const RemoteOperationResult replaceResult = remoteFileSystem.rename(temporaryPath, normalizedTarget);
    if (!replaceResult.success)
    {
        const RemoteOperationResult restoreResult = remoteFileSystem.rename(backupPath, normalizedTarget);
        const RemoteOperationResult cleanupResult = cleanupRemoteTree(remoteFileSystem, temporaryPath);
        std::string message = restoreResult.success
            ? "覆盖远程目录失败，已从备份恢复原目录，备份路径为 " + backupPath
                + "。 " + replaceResult.message
            : "覆盖远程目录失败，且无法从备份恢复原目录，备份路径为 " + backupPath
                + "。 " + restoreResult.message + "。覆盖错误详情为 " + replaceResult.message;
        if (!cleanupResult.success)
        {
            message += "。清理临时目录失败，路径为 " + temporaryPath + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult cleanupResult = cleanupRemoteTree(remoteFileSystem, backupPath);
    if (!cleanupResult.success)
    {
        return {false, "已覆盖远程目录，清理备份失败，备份路径为 "
                + backupPath + "。 " + cleanupResult.message};
    }
    return {true, "已安全覆盖远程目录"};
}

RemoteOperationResult downloadDirectoryReplacing(
    RemoteFileSystem &remoteFileSystem,
    const std::string &remoteDirectoryPath,
    const std::string &localDirectoryPath,
    TransferProgressCallback progress,
    DirectoryEntryProgressCallback entryProgress)
{
    const std::filesystem::path targetPath = std::filesystem::u8path(localDirectoryPath);
    std::error_code localError;
    const std::filesystem::file_status targetStatus = std::filesystem::symlink_status(targetPath, localError);
    if (localError || !std::filesystem::is_directory(targetStatus) || std::filesystem::is_symlink(targetStatus))
    {
        return {false, "本地覆盖目标必须是普通目录，路径为 " + localDirectoryPath};
    }

    const std::string normalizedSource = normalizeRemotePath(remoteDirectoryPath);
    const std::string sourceName = remoteBaseName(normalizedSource);
    if (sourceName.empty())
    {
        return {false, "用于覆盖的远程源目录不能是根目录"};
    }

    std::vector<FileItem> sourceSiblings;
    try
    {
        sourceSiblings = remoteFileSystem.listDirectory(remoteParentPath(normalizedSource));
    }
    catch (const std::exception &error)
    {
        return {false, std::string("无法检查用于覆盖的远程源目录。 ") + error.what()};
    }
    const auto source = std::find_if(sourceSiblings.begin(), sourceSiblings.end(), [&normalizedSource](const FileItem &item) {
        return normalizeRemotePath(item.path) == normalizedSource;
    });
    if (source == sourceSiblings.end() || source->type != FileItemType::Directory)
    {
        return {false, "用于覆盖的远程源必须是目录，路径为 " + normalizedSource};
    }

    struct RemoteEntry
    {
        std::string remotePath;
        std::filesystem::path relativePath;
        bool directory = false;
        std::int64_t size = -1;
    };

    std::vector<RemoteEntry> remoteEntries;
    std::set<std::string> visitedDirectories;
    std::int64_t totalBytes = 0;
    bool totalBytesKnown = true;
    std::string scanError;
    std::function<bool(const std::string &, const std::filesystem::path &)> collectDirectory;
    collectDirectory = [&](const std::string &remotePath, const std::filesystem::path &relativePath) {
        const std::string normalizedPath = normalizeRemotePath(remotePath);
        if (!visitedDirectories.insert(normalizedPath).second)
        {
            scanError = "远程源目录存在循环引用，路径为 " + normalizedPath;
            return false;
        }

        std::vector<FileItem> children;
        try
        {
            children = remoteFileSystem.listDirectory(normalizedPath);
        }
        catch (const std::exception &error)
        {
            scanError = std::string("无法列出远程源目录中的内容，目录为 ")
                + normalizedPath + "。 " + error.what();
            return false;
        }

        for (const FileItem &child : children)
        {
            if (!isValidRemoteChildName(child.name))
            {
                scanError = "远程源目录中包含无效的子项目名称，路径为 "
                    + normalizedPath;
                return false;
            }
            const std::string expectedRemotePath = joinRemotePath(normalizedPath, child.name);
            if (normalizeRemotePath(child.path) != expectedRemotePath)
            {
                scanError = "远程源目录中的子项目路径与预期不符，路径为 " + child.path;
                return false;
            }

            RemoteEntry entry;
            entry.remotePath = expectedRemotePath;
            entry.relativePath = relativePath / std::filesystem::u8path(child.name);
            entry.directory = child.type == FileItemType::Directory;
            entry.size = child.size;
            if (entry.directory)
            {
                remoteEntries.push_back(entry);
                if (!collectDirectory(expectedRemotePath, entry.relativePath))
                {
                    return false;
                }
                continue;
            }
            if (child.type != FileItemType::File && child.type != FileItemType::Other)
            {
                scanError = "不支持的远程目录项目，路径为 " + expectedRemotePath;
                return false;
            }
            if (entry.size < 0)
            {
                totalBytesKnown = false;
            }
            else if (entry.size > std::numeric_limits<std::int64_t>::max() - totalBytes)
            {
                scanError = "远程源目录总大小超出进度统计范围，路径为 " + normalizedSource;
                return false;
            }
            else
            {
                totalBytes += entry.size;
            }
            remoteEntries.push_back(std::move(entry));
        }
        return true;
    };

    if (!collectDirectory(normalizedSource, {}))
    {
        return {false, scanError};
    }
    const std::int64_t reportedTotalBytes = totalBytesKnown ? totalBytes : -1;

    const std::filesystem::path parent = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::current_path();
    const std::filesystem::path temporaryPath = uniqueLocalArtifactPath(parent, "download-directory");
    const std::filesystem::path backupPath = uniqueLocalArtifactPath(parent, "backup-directory");
    if (temporaryPath.empty() || backupPath.empty() || temporaryPath == backupPath)
    {
        return {false, "无法为本地目录分配唯一的临时路径和备份路径"};
    }

    std::filesystem::create_directory(temporaryPath, localError);
    if (localError)
    {
        return {false, "创建本地临时目录失败，路径为 "
                + localPathText(temporaryPath) + "。 " + localError.message()};
    }
    const auto failAndCleanTemporary = [&](const std::string &message) {
        const RemoteOperationResult cleanupResult = cleanupLocalTree(temporaryPath);
        return cleanupResult.success
            ? RemoteOperationResult{false, message}
            : RemoteOperationResult{false, message + "。清理临时目录失败，路径为 "
                    + localPathText(temporaryPath) + "。 " + cleanupResult.message};
    };

    if (entryProgress)
    {
        for (const RemoteEntry &entry : remoteEntries)
        {
            if (!entry.directory)
            {
                entryProgress(
                    entry.relativePath.generic_u8string(),
                    0,
                    entry.size,
                    DirectoryEntryTransferState::Pending);
            }
        }
    }

    std::int64_t completedBytes = 0;
    const auto notifyProgress = [&](std::int64_t transferredBytes) {
        return progress ? progress(transferredBytes, reportedTotalBytes) : true;
    };
    if (!notifyProgress(0))
    {
        return failAndCleanTemporary("下载前已取消覆盖本地目录");
    }

    for (const RemoteEntry &entry : remoteEntries)
    {
        if (!notifyProgress(completedBytes))
        {
            return failAndCleanTemporary("下载过程中已取消覆盖本地目录");
        }
        const std::filesystem::path localEntryPath = temporaryPath / entry.relativePath;
        if (entry.directory)
        {
            std::filesystem::create_directory(localEntryPath, localError);
            if (localError)
            {
                return failAndCleanTemporary("创建本地临时子目录失败，路径为 "
                    + localPathText(localEntryPath) + "。 " + localError.message());
            }
            continue;
        }

        std::int64_t downloadedFileBytes = 0;
        const std::string relativePath = entry.relativePath.generic_u8string();
        if (entryProgress)
        {
            entryProgress(relativePath, 0, entry.size, DirectoryEntryTransferState::Running);
        }
        auto lastEntryProgressAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);
        const RemoteOperationResult downloadResult = remoteFileSystem.downloadFile(
            entry.remotePath,
            localPathText(localEntryPath),
            [&](std::int64_t fileBytes, std::int64_t) {
                downloadedFileBytes = std::max(downloadedFileBytes, std::max<std::int64_t>(0, fileBytes));
                const auto now = std::chrono::steady_clock::now();
                if (entryProgress
                    && ((entry.size >= 0 && downloadedFileBytes >= entry.size)
                        || std::chrono::duration_cast<std::chrono::milliseconds>(now - lastEntryProgressAt).count() >= 100))
                {
                    entryProgress(
                        relativePath,
                        downloadedFileBytes,
                        entry.size,
                        DirectoryEntryTransferState::Running);
                    lastEntryProgressAt = now;
                }
                return notifyProgress(completedBytes + downloadedFileBytes);
            });
        if (!downloadResult.success)
        {
            if (entryProgress)
            {
                entryProgress(
                    relativePath,
                    downloadedFileBytes,
                    entry.size,
                    DirectoryEntryTransferState::Failed);
            }
            return failAndCleanTemporary("下载文件到本地临时目录失败，文件路径为 "
                + localPathText(localEntryPath) + "。 " + downloadResult.message);
        }
        if (entryProgress)
        {
            entryProgress(
                relativePath,
                entry.size >= 0 ? entry.size : downloadedFileBytes,
                entry.size,
                DirectoryEntryTransferState::Completed);
        }
        completedBytes += entry.size >= 0 ? entry.size : downloadedFileBytes;
    }
    if (!notifyProgress(totalBytesKnown ? totalBytes : completedBytes))
    {
        return failAndCleanTemporary("下载完成后已取消覆盖本地目录");
    }

    localError.clear();
    const std::filesystem::file_status currentTargetStatus = std::filesystem::symlink_status(targetPath, localError);
    if (localError || !std::filesystem::is_directory(currentTargetStatus)
        || std::filesystem::is_symlink(currentTargetStatus))
    {
        return failAndCleanTemporary("本地目标目录在覆盖前已发生变化，路径为 " + localDirectoryPath);
    }

    std::filesystem::rename(targetPath, backupPath, localError);
    if (localError)
    {
        return failAndCleanTemporary("备份原本地目录失败，备份路径为 "
            + localPathText(backupPath) + "。 " + localError.message());
    }

    localError.clear();
    std::filesystem::rename(temporaryPath, targetPath, localError);
    if (localError)
    {
        const std::string replaceError = localError.message();
        std::error_code restoreError;
        std::filesystem::rename(backupPath, targetPath, restoreError);
        const RemoteOperationResult cleanupResult = cleanupLocalTree(temporaryPath);
        std::string message = !restoreError
            ? "覆盖本地目录失败，已从备份恢复原目录，备份路径为 "
                + localPathText(backupPath) + "。 " + replaceError
            : "覆盖本地目录失败，且无法从备份恢复原目录，备份路径为 "
                + localPathText(backupPath) + "。 " + restoreError.message() + "。覆盖错误详情为 " + replaceError;
        if (!cleanupResult.success)
        {
            message += "。清理临时目录失败，路径为 "
                + localPathText(temporaryPath) + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult cleanupResult = cleanupLocalTree(backupPath);
    if (!cleanupResult.success)
    {
        return {false, "已覆盖本地目录，清理备份失败，备份路径为 "
                + localPathText(backupPath) + "。 " + cleanupResult.message};
    }
    return {true, "已安全覆盖本地目录"};
}

RemoteOperationResult downloadFileReplacing(
    RemoteFileSystem &remoteFileSystem,
    const std::string &remotePath,
    const std::string &localPath,
    TransferProgressCallback progress)
{
    const std::filesystem::path targetPath = std::filesystem::u8path(localPath);
    std::error_code error;
    const std::filesystem::file_status targetStatus = std::filesystem::symlink_status(targetPath, error);
    if (error || !std::filesystem::is_regular_file(targetStatus))
    {
        return {false, "本地覆盖目标必须是普通文件，路径为 " + localPath};
    }

    const std::filesystem::path parent = targetPath.has_parent_path()
        ? targetPath.parent_path()
        : std::filesystem::current_path();
    const std::filesystem::path temporaryPath = uniqueLocalArtifactPath(parent, "download");
    const std::filesystem::path backupPath = uniqueLocalArtifactPath(parent, "backup");
    if (temporaryPath.empty() || backupPath.empty() || temporaryPath == backupPath)
    {
        return {false, "无法为本地文件分配唯一的临时路径和备份路径"};
    }

    const RemoteOperationResult downloadResult = remoteFileSystem.downloadFile(
        remotePath,
        localPathText(temporaryPath),
        std::move(progress));
    if (!downloadResult.success)
    {
        const RemoteOperationResult cleanupResult = cleanupLocalFile(temporaryPath);
        std::string message = "下载到本地临时文件失败，路径为 " + localPathText(temporaryPath) + "。 " + downloadResult.message;
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + localPathText(temporaryPath) + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    error.clear();
    const std::filesystem::file_status currentTargetStatus = std::filesystem::symlink_status(targetPath, error);
    if (error || !std::filesystem::is_regular_file(currentTargetStatus))
    {
        const RemoteOperationResult cleanupResult = cleanupLocalFile(temporaryPath);
        std::string message = "本地目标文件在覆盖前已发生变化，路径为 " + localPath;
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + localPathText(temporaryPath) + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    std::filesystem::rename(targetPath, backupPath, error);
    if (error)
    {
        const RemoteOperationResult cleanupResult = cleanupLocalFile(temporaryPath);
        std::string message = "备份原本地文件失败，备份路径为 " + localPathText(backupPath) + "。 " + error.message();
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + localPathText(temporaryPath) + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    error.clear();
    std::filesystem::rename(temporaryPath, targetPath, error);
    if (error)
    {
        const std::string replaceError = error.message();
        std::error_code restoreError;
        std::filesystem::rename(backupPath, targetPath, restoreError);
        const RemoteOperationResult cleanupResult = cleanupLocalFile(temporaryPath);
        std::string message;
        if (!restoreError)
        {
            message = "覆盖本地文件失败，已从备份恢复原文件，备份路径为 " + localPathText(backupPath)
                + "。 " + replaceError;
        }
        else
        {
            message = "覆盖本地文件失败，且无法从备份恢复原文件，备份路径为 " + localPathText(backupPath)
                + "。 " + restoreError.message() + "。覆盖错误详情为 " + replaceError;
        }
        if (!cleanupResult.success)
        {
            message += "。清理临时文件失败，路径为 " + localPathText(temporaryPath) + "。 " + cleanupResult.message;
        }
        return {false, message};
    }

    const RemoteOperationResult cleanupResult = cleanupLocalFile(backupPath);
    if (!cleanupResult.success)
    {
        return {false, "已覆盖本地文件，清理备份失败，备份路径为 " + localPathText(backupPath)
                + "。 " + cleanupResult.message};
    }
    return {true, "已安全覆盖本地文件"};
}
}

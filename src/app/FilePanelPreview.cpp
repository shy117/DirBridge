#include "FilePanelPreviewChecks.h"
#include "core/FakeRemoteFileSystem.h"
#include "ui/FilePanel.h"
#include "ui/panel_shared.h"

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSplitter>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextStream>

#include <exception>
#include <optional>

namespace
{
/**
 * @brief 将预览面板接到假远程后端。预览中的上传下载只模拟普通文件。
 * @param local 本地面板，自动检查时使用临时目录。
 * @param remote 远程面板。
 * @param backend 假远程后端，生命周期须覆盖面板。
 * @param initialPath 用来启动远程面板的模拟目录。
 */
void connectPreview(FilePanel &local, FilePanel &remote, FakeRemoteFileSystem &backend, const QString &initialPath)
{
    const auto showRemote = [&remote, &backend](const QString &path, bool addToHistory) {
        try
        {
            remote.setRemoteItems(path, backend.listDirectory(path.toStdString()), {}, addToHistory);
        }
        catch (const std::exception &error)
        {
            remote.setRemoteError(QString::fromUtf8(error.what()));
        }
    };
    const auto applyRemoteResult = [&remote, showRemote](const RemoteOperationResult &result) {
        if (result.success)
        {
            showRemote(remote.currentPath(), false);
        }
        else
        {
            remote.setRemoteError(QString::fromStdString(result.message));
        }
    };
    const auto remoteChild = [](const QString &directory, const QString &name) {
        return (directory.endsWith('/') ? directory : directory + '/') + name;
    };
    const auto upload = [&backend, applyRemoteResult, remoteChild](const QStringList &paths, const QString &directory) {
        for (const QString &path : paths)
        {
            const QFileInfo file(path);
            const QString target = remoteChild(directory, file.fileName());
            if (file.isFile())
            {
                applyRemoteResult(backend.uploadFile(path.toStdString(), target.toStdString()));
            }
        }
    };
    const auto download = [&local, &backend](const QString &source, const QString &directory) {
        const QString target = QDir(directory).filePath(QFileInfo(source).fileName());
        const QFileInfo targetInfo(target);
        if (!targetInfo.exists() && !targetInfo.isSymLink())
        {
            backend.downloadFile(source.toStdString(), target.toStdString());
        }
        local.refresh();
    };
    remote.setRemoteSessionId("file-panel-preview");
    remote.setRemoteKnownDirectories({"/", "/home", "/home/testuser", initialPath});
    remote.setRemotePathRequestedHandler(showRemote);
    remote.setRemoteRefreshRequestedHandler([&remote, showRemote]() {
        showRemote(remote.currentPath(), false);
    });
    remote.setRemoteCreateDirectoryRequestedHandler([&backend, applyRemoteResult](const QString &path) {
        applyRemoteResult(backend.createDirectory(path.toStdString()));
    });
    remote.setRemoteCreateFileRequestedHandler([&backend, applyRemoteResult](const QString &path) {
        applyRemoteResult(backend.createFile(path.toStdString()));
    });
    remote.setRemoteRemoveRequestedHandler([&backend, applyRemoteResult](const QString &path, bool) {
        applyRemoteResult(backend.remove(path.toStdString()));
    });
    remote.setRemoteRenameRequestedHandler([&backend, applyRemoteResult](const QString &source, const QString &target) {
        applyRemoteResult(backend.rename(source.toStdString(), target.toStdString()));
    });
    remote.setLocalFilesDroppedOnRemoteHandler(upload);
    local.setLocalUploadRequestedHandler([&remote, upload](const QString &path) {
        upload({path}, remote.currentPath());
    });
    remote.setRemoteDownloadRequestedHandler([&local, download](const QString &path, bool directory) {
        if (!directory)
        {
            download(path, local.currentPath());
        }
    });
    local.setRemoteFilesDroppedOnLocalHandler([download](const QList<RemoteTransferItem> &items, const QString &directory) {
        for (const RemoteTransferItem &item : items)
        {
            if (!item.isDirectory)
            {
                download(item.path, directory);
            }
        }
    });
    showRemote(initialPath, true);
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    const bool check = app.arguments().contains("--check");
    std::optional<QTemporaryDir> directory;
    QString initialLocalPath;
    if (check)
    {
        directory.emplace();
        if (!directory->isValid() || !QDir(directory->path()).mkdir("subfolder"))
        {
            QTextStream(stderr) << "Unable to create the preview check directory\n";
            return 1;
        }
        QFile file(directory->filePath("local.txt"));
        if (!file.open(QIODevice::WriteOnly) || file.write("FilePanel preview\n") < 0)
        {
            QTextStream(stderr) << "Unable to create the local preview check file\n";
            return 1;
        }
        initialLocalPath = directory->path();
    }

    FakeRemoteFileSystem backend;
    SiteProfile profile;
    profile.host = "file-panel-preview";
    const QString remotePath = "/home/testuser/remote_test";
    if (!backend.connect(profile).success
        || !backend.createFile((remotePath + "/archive.zip").toStdString()).success
        || !backend.createFile((remotePath + "/manual.pdf").toStdString()).success)
    {
        QTextStream(stderr) << "Unable to prepare the fake remote directory\n";
        return 1;
    }

    QSplitter window(Qt::Horizontal);
    window.setWindowTitle("FilePanel 预览 — 本地 / 模拟远程");
    auto *localTabs = new QTabWidget(&window);
    localTabs->setObjectName("localTabs");
    auto *local = new FilePanel(FilePanel::Mode::Local, localTabs, initialLocalPath);
    localTabs->addTab(local, panel_shared::localTabTitle(local->currentPath()));
    local->setLocalPathChangedHandler([localTabs, local](const QString &path) {
        localTabs->setTabText(localTabs->indexOf(local), panel_shared::localTabTitle(path));
    });

    auto *remoteTabs = new QTabWidget(&window);
    remoteTabs->setObjectName("remoteTabs");
    remoteTabs->setTabsClosable(true);
    auto *remote = new FilePanel(FilePanel::Mode::RemotePlaceholder, remoteTabs);
    remoteTabs->addTab(remote, "远程：模拟");
    QObject::connect(remoteTabs, &QTabWidget::tabCloseRequested, remoteTabs, [remoteTabs, local](int index) {
        remoteTabs->removeTab(index);
        remoteTabs->hide();
        local->setLocalUploadRequestedHandler({});
    });
    connectPreview(*local, *remote, backend, remotePath);
    window.resize(1320, 540);
    window.setSizes({660, 660});
    window.show();

    if (check)
    {
        const bool ok = checkFilePanelPreview(*local, *remote);
        QTextStream(stderr) << (ok ? "File panel check passed\n" : "File panel check failed\n");
        return ok ? 0 : 1;
    }
    return app.exec();
}

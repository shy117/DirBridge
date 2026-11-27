#include "ui/MainWindow.h"

#include "ui/ExternalEditManager.h"

#include "logging/AppLogger.h"
#include "ui/FilePanel.h"
#include "ui/SessionManagerWidget.h"
#include "ui/panel_shared.h"
#include "ui/window_shared.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>

#include <QComboBox>
#include <QDockWidget>
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QEventLoop>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QUuid>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QUrl>

#ifdef _WIN32
#include "platform/windows/WindowsShellDataObject.h"

#include <QDir>
#include <QFile>
#include <QPointer>
#include <QProgressDialog>
#include <QSet>
#include <QStandardPaths>
#endif

using namespace window_shared;

#ifdef _WIN32
struct MainWindow::RemoteShellDrag
{
    std::atomic_bool released{false};
    QList<RemoteTransferItem> internalMoveItems;
    QString internalMoveDirectory;
};

namespace
{
struct ShellPreparationResult
{
    std::vector<WindowsShellDragFile> files;
    QString error;
    bool canceled = false;
};

struct ShellTransferParent
{
    QString id;
    QString name;
    QString remotePath;
};

struct ShellTransferCallbacks
{
    std::function<void(
        const QString &,
        const QString &,
        const QString &,
        const ShellTransferParent &,
        qint64,
        const std::shared_ptr<std::atomic_bool> &)> started;
    std::function<void(const QString &, std::int64_t, std::int64_t)> progressed;
    std::function<void(const QString &, const RemoteOperationResult &, bool)> finished;
};

QString shellSafeSegment(const QString &rawName)
{
    QString sanitized;
    sanitized.reserve(rawName.size());
    for (const QChar character : rawName)
    {
        const ushort code = character.unicode();
        if (code < 0x20 || QStringLiteral("<>:\"/\\|?*").contains(character))
        {
            sanitized.append('_');
        }
        else
        {
            sanitized.append(character);
        }
    }
    while (sanitized.endsWith(' ') || sanitized.endsWith('.'))
    {
        sanitized.chop(1);
    }
    if (sanitized.isEmpty())
    {
        sanitized = "_";
    }

    const QString stem = sanitized.section('.', 0, 0).toUpper();
    static const QSet<QString> reservedNames{
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    if (reservedNames.contains(stem))
    {
        sanitized.prepend('_');
    }
    return sanitized.left(120);
}

QString uniqueShellPath(const QString &parent, const QString &rawName, QSet<QString> &usedPaths)
{
    constexpr int maxShellRelativePathLength = 240;
    QString safeName = shellSafeSegment(rawName);
    const int availableNameLength = maxShellRelativePathLength - parent.size() - (parent.isEmpty() ? 0 : 1);
    if (availableNameLength <= 0)
    {
        return {};
    }
    if (safeName.size() > availableNameLength)
    {
        safeName = availableNameLength == 1
            ? QStringLiteral("~")
            : safeName.left(availableNameLength - 1) + '~';
    }
    const auto relativePath = [&parent](const QString &name) {
        return parent.isEmpty() ? name : parent + '/' + name;
    };
    QString candidateName = safeName;
    QString candidate = relativePath(candidateName);
    int suffix = 1;
    while (usedPaths.contains(candidate.toLower()))
    {
        const QString marker = QString(" (%1)").arg(suffix++);
        const int dot = safeName.lastIndexOf('.');
        QString stem = dot > 0 ? safeName.left(dot) : safeName;
        QString extension = dot > 0 ? safeName.mid(dot) : QString();
        if (marker.size() >= availableNameLength)
        {
            return {};
        }
        if (extension.size() + marker.size() >= availableNameLength)
        {
            extension.clear();
        }
        stem = stem.left(availableNameLength - marker.size() - extension.size());
        if (stem.isEmpty())
        {
            return {};
        }
        candidateName = stem + marker + extension;
        candidate = relativePath(candidateName);
    }
    usedPaths.insert(candidate.toLower());
    return candidate;
}

WindowsShellDragFile makeShellFile(
    const std::shared_ptr<RemoteFileSystem> &fileSystem,
    const QString &remotePath,
    const QString &relativePath,
    const ShellTransferParent &transferParent,
    qint64 size,
    const ShellTransferCallbacks &transferCallbacks)
{
    WindowsShellDragFile file;
    file.fileName = QDir::toNativeSeparators(relativePath).toStdWString();
    file.size = size >= 0 ? static_cast<unsigned long long>(size) : 0ULL;
    file.materialize = [fileSystem, remotePath, relativePath, transferParent, size, transferCallbacks](
                           std::wstring &temporaryPath,
                           const std::shared_ptr<std::atomic_bool> &canceled) {
        const QString tempRoot = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
        if (tempRoot.isEmpty() || canceled->load())
        {
            return false;
        }
        const QString localPath = QDir(tempRoot).filePath(
            QString("DirBridgeShellDrop-%1.tmp").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        temporaryPath = QDir::toNativeSeparators(localPath).toStdWString();
        const QString transferId = QString("shell-download-%1").arg(
            QUuid::createUuid().toString(QUuid::WithoutBraces));
        if (transferCallbacks.started)
        {
            transferCallbacks.started(
                transferId,
                relativePath.section('/', -1),
                remotePath,
                transferParent,
                size,
                canceled);
        }
        const RemoteOperationResult result = fileSystem->downloadFile(
            remotePath.toStdString(),
            localPath.toStdString(),
            [canceled, transferCallbacks, transferId](std::int64_t transferredBytes, std::int64_t totalBytes) {
                if (transferCallbacks.progressed)
                {
                    transferCallbacks.progressed(transferId, transferredBytes, totalBytes);
                }
                return !canceled->load();
            });
        if (transferCallbacks.finished)
        {
            transferCallbacks.finished(transferId, result, canceled->load());
        }
        if (!result.success)
        {
            QFile::remove(localPath);
            temporaryPath.clear();
            return false;
        }
        return true;
    };
    return file;
}

bool appendShellNode(
    const std::shared_ptr<RemoteFileSystem> &fileSystem,
    const QString &remotePath,
    const QString &name,
    bool isDirectory,
    qint64 size,
    const QString &parentRelativePath,
    const ShellTransferParent &transferParent,
    QSet<QString> &usedPaths,
    std::vector<WindowsShellDragFile> &files,
    const ShellTransferCallbacks &transferCallbacks,
    const std::shared_ptr<std::atomic_bool> &canceled,
    const std::shared_ptr<std::atomic_int> &visited,
    QString *error)
{
    if (canceled->load())
    {
        return false;
    }
    const QString relativePath = uniqueShellPath(parentRelativePath, name, usedPaths);
    if (relativePath.isEmpty())
    {
        if (error != nullptr)
        {
            *error = QString("目录层级或同名项目数量超出 Windows 文件名限制：%1").arg(remotePath);
        }
        return false;
    }
    if (isDirectory)
    {
        WindowsShellDragFile directory;
        directory.fileName = QDir::toNativeSeparators(relativePath).toStdWString();
        directory.isDirectory = true;
        files.push_back(std::move(directory));
        visited->fetch_add(1);

        std::vector<FileItem> children;
        try
        {
            children = fileSystem->listDirectory(remotePath.toStdString());
        }
        catch (const std::exception &exception)
        {
            if (error != nullptr)
            {
                *error = QString::fromUtf8(exception.what());
            }
            return false;
        }
        for (const FileItem &child : children)
        {
            if (!appendShellNode(
                    fileSystem,
                    QString::fromStdString(child.path),
                    QString::fromStdString(child.name),
                    child.type == FileItemType::Directory,
                    child.size,
                    relativePath,
                    transferParent,
                    usedPaths,
                    files,
                    transferCallbacks,
                    canceled,
                    visited,
                    error))
            {
                return false;
            }
        }
        return true;
    }

    files.push_back(makeShellFile(
        fileSystem,
        remotePath,
        relativePath,
        transferParent,
        size,
        transferCallbacks));
    visited->fetch_add(1);
    return true;
}

ShellPreparationResult collectShellFiles(
    const std::shared_ptr<RemoteFileSystem> &fileSystem,
    const QList<RemoteTransferItem> &items,
    const ShellTransferCallbacks &transferCallbacks,
    const std::shared_ptr<std::atomic_bool> &canceled,
    const std::shared_ptr<std::atomic_int> &visited)
{
    ShellPreparationResult prepared;
    QSet<QString> usedPaths;
    for (const RemoteTransferItem &item : items)
    {
        ShellTransferParent transferParent;
        if (item.isDirectory)
        {
            transferParent.id = QString("shell-download-directory-%1").arg(
                QUuid::createUuid().toString(QUuid::WithoutBraces));
            transferParent.name = item.name;
            transferParent.remotePath = item.path;
        }
        if (!appendShellNode(
                fileSystem,
                item.path,
                item.name,
                item.isDirectory,
                item.size,
                QString(),
                transferParent,
                usedPaths,
                prepared.files,
                transferCallbacks,
                canceled,
                visited,
                &prepared.error))
        {
            prepared.canceled = canceled->load();
            return prepared;
        }
    }
    return prepared;
}

ShellPreparationResult prepareShellFilesBlocking(
    const std::shared_ptr<RemoteFileSystem> &fileSystem,
    const QList<RemoteTransferItem> &items,
    const ShellTransferCallbacks &transferCallbacks)
{
    return collectShellFiles(
        fileSystem,
        items,
        transferCallbacks,
        std::make_shared<std::atomic_bool>(false),
        std::make_shared<std::atomic_int>(0));
}

ShellPreparationResult prepareShellFilesWithDialog(
    const std::shared_ptr<RemoteFileSystem> &fileSystem,
    const QList<RemoteTransferItem> &items,
    const ShellTransferCallbacks &transferCallbacks,
    QWidget *parent)
{
    auto canceled = std::make_shared<std::atomic_bool>(false);
    auto visited = std::make_shared<std::atomic_int>(0);
    auto future = std::async(std::launch::async, [fileSystem, items, transferCallbacks, canceled, visited]() {
        return collectShellFiles(fileSystem, items, transferCallbacks, canceled, visited);
    });

    QProgressDialog progress("正在准备 Windows 文件数据…", "取消", 0, 0, parent);
    progress.setWindowModality(Qt::WindowModal);
    progress.setMinimumDuration(0);
    progress.setAutoClose(false);
    QElapsedTimer elapsed;
    elapsed.start();
    bool progressShown = false;
    while (future.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
    {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        progress.setLabelText(QString("正在准备 Windows 文件数据（已发现 %1 项）…").arg(visited->load()));
        if (!progressShown && elapsed.elapsed() >= 300)
        {
            progress.show();
            progressShown = true;
        }
        if (progress.wasCanceled())
        {
            canceled->store(true);
        }
    }
    progress.close();
    try
    {
        return future.get();
    }
    catch (const std::exception &exception)
    {
        ShellPreparationResult failed;
        failed.error = QString::fromUtf8(exception.what());
        return failed;
    }
}
} // namespace
#endif

void MainWindow::setupSessionManager()
{
    m_sessionManager = new SessionManagerWidget(m_siteCatalog, m_sessionDock);
    m_sessionDock->setWidget(m_sessionManager);
    connect(m_sessionManager, &SessionManagerWidget::siteActivated, this, [this](const QString &id) {
        if (const SiteProfile *profile = m_siteCatalog.find(id))
        {
            fillQuickConnectFromSite(*profile);
        }
    });
    connect(m_sessionManager, &SessionManagerWidget::connectRequested, this, [this](const QString &id, const QString &path) {
        if (path.isEmpty())
        {
            connectSiteAtIndex(siteIndexById(id.toStdString()));
        }
        else
        {
            connectRecentSession(id.toStdString(), path);
        }
    });
    connect(m_sessionManager, &SessionManagerWidget::sshTerminalRequested, this, [this](const QString &id) {
        if (const SiteProfile *profile = m_siteCatalog.find(id))
        {
            openSshTerminal(*profile);
        }
    });
    connect(m_sessionManager, &SessionManagerWidget::removeRecentRequested, this, [this](const QString &id) {
        removeRecentSession(id.toStdString());
    });
    connect(m_sessionManager, &SessionManagerWidget::clearRecentRequested, this, &MainWindow::clearRecentSessions);
    connect(m_sessionManager, &SessionManagerWidget::statusMessage, this, [this](const QString &message) {
        statusBar()->showMessage(message);
    });
}

void MainWindow::populateSessionManager()
{
    if (m_sessionManager == nullptr)
    {
        return;
    }
    QString id;
    QString status;
    if (const RemoteSession *session = currentRemoteSession())
    {
        id = QString::fromStdString(session->profile.id);
        status = session->connecting ? "（当前，连接中）" : session->connected ? "（当前）" : "（当前，断开）";
    }
    m_sessionManager->setSessions(m_settings.recentSessions, id, status);
}

/**
 * @brief 为远程标签页安装自定义关闭按钮。
 * @param index 需要安装关闭按钮的标签页索引。
 */
void MainWindow::installRemoteTabCloseButton(int index)
{
    if (m_remoteTabs == nullptr || index < 0 || index >= m_remoteTabs->count())
    {
        return;
    }

    auto *closeButton = new QPushButton(QString::fromUtf8("×"), m_remoteTabs->tabBar());
    closeButton->setObjectName("remoteTabCloseButton");
    closeButton->setFlat(true);
    closeButton->setFixedSize(16, 16);
    closeButton->setCursor(Qt::ArrowCursor);
    closeButton->setToolTip("关闭会话");
    closeButton->setStyleSheet(
        "QPushButton#remoteTabCloseButton {"
        "border: none;"
        "border-radius: 8px;"
        "font-size: 13px;"
        "font-weight: 600;"
        "padding: 0;"
        "}"
        "QPushButton#remoteTabCloseButton:hover {"
        "background: #E5E7EB;"
        "color: #222222;"
        "}"
        "QPushButton#remoteTabCloseButton:pressed {"
        "background: #D1D5DB;"
        "}"
    );

    connect(closeButton, &QPushButton::clicked, this, [this, closeButton]() {
        if (m_remoteTabs == nullptr)
        {
            return;
        }
        const QPoint tabBarPosition = closeButton->mapTo(
            m_remoteTabs->tabBar(),
            closeButton->rect().center());
        const int tabIndex = m_remoteTabs->tabBar()->tabAt(tabBarPosition);
        if (tabIndex >= 0)
        {
            closeRemoteTab(tabIndex);
        }
    });

    m_remoteTabs->tabBar()->setTabButton(index, QTabBar::RightSide, closeButton);
}

/**
 * @brief 关闭指定远程标签页，并在必要时同步清理会话状态。
 * @param index 需要关闭的标签页索引。
 */
void MainWindow::closeRemoteTab(int index)
{
    if (m_remoteTabs == nullptr || index < 0 || index >= m_remoteTabs->count())
    {
        return;
    }

    auto *panel = dynamic_cast<FilePanel *>(m_remoteTabs->widget(index));
    RemoteSession *session = remoteSessionByPanel(panel);
    if (session == nullptr)
    {
        if (m_remoteSessions.empty())
        {
            return;
        }
        QWidget *widget = m_remoteTabs->widget(index);
        m_remoteTabs->removeTab(index);
        if (widget != nullptr)
        {
            delete widget;
        }
    }
    else
    {
        if (session->connecting)
        {
            cancelRemoteConnection(*session);
        }
        if (hasRunningTransferForSession(session->id))
        {
            showWarningMessage("无法关闭会话", "当前远程会话仍有后台操作或传输任务正在运行，请等待完成或先取消传输。");
            return;
        }
        if (m_externalEditManager != nullptr)
        {
            m_externalEditManager->closeSessionDocuments(session->id);
        }
        if (session->fileSystem != nullptr && session->connected)
        {
            session->fileSystem->disconnect();
        }
        const QString displayName = session->displayName;
        QWidget *widget = session->panel;
        m_remoteTabs->removeTab(index);
        if (widget != nullptr)
        {
            delete widget;
        }
        m_remoteSessions.erase(std::remove_if(m_remoteSessions.begin(), m_remoteSessions.end(), [session](const std::unique_ptr<RemoteSession> &candidate) {
            return candidate.get() == session;
        }), m_remoteSessions.end());
        appendLog("INFO", QString("已关闭远程会话：%1").arg(displayName));
    }

    RemoteSession *current = currentRemoteSession();
    m_remotePanel = current == nullptr ? dynamic_cast<FilePanel *>(m_remoteTabs->currentWidget()) : current->panel;

    updateRemoteConnectionActions();
    updateFileSplitterLayout();
    updateFileTreeActionState();
    populateSessionManager();
}

/**
 * @brief 为远程标签页弹出重连、断开和关闭相关菜单。
 * @param position 右键发生在标签栏中的位置。
 */
void MainWindow::showRemoteTabContextMenu(const QPoint &position)
{
    if (m_remoteTabs == nullptr)
    {
        return;
    }

    const int tabIndex = m_remoteTabs->tabBar()->tabAt(position);
    if (tabIndex < 0)
    {
        return;
    }

    auto *panel = dynamic_cast<FilePanel *>(m_remoteTabs->widget(tabIndex));
    RemoteSession *session = remoteSessionByPanel(panel);
    if (session == nullptr)
    {
        return;
    }

    QMenu menu(m_remoteTabs);
    QAction *terminalAction = nullptr;
    if (session->profile.protocol == RemoteProtocol::Sftp)
    {
        terminalAction = menu.addAction(
            fluentIcon("more_horizontal"),
            "打开 SSH 终端");
        menu.addSeparator();
    }
    QAction *reconnectAction = menu.addAction(fluentIcon("arrow_sync"), "重连");
    QAction *disconnectAction = menu.addAction(fluentIcon("dismiss_circle"), "断开");
    QAction *closeAction = menu.addAction(fluentIcon("dismiss_circle"), "关闭会话");
    reconnectAction->setEnabled(!session->connecting && !hasRunningTransferForSession(session->id));
    disconnectAction->setEnabled(session->connected && !session->connecting && !hasRunningTransferForSession(session->id));

    QAction *selected = menu.exec(m_remoteTabs->tabBar()->mapToGlobal(position));
    if (selected == terminalAction)
    {
        openSshTerminal(session->profile);
    }
    else if (selected == reconnectAction)
    {
        m_remoteTabs->setCurrentIndex(tabIndex);
        reconnectRemoteSession(*session);
    }
    else if (selected == disconnectAction)
    {
        m_remoteTabs->setCurrentIndex(tabIndex);
        disconnectRemote();
    }
    else if (selected == closeAction)
    {
        closeRemoteTab(tabIndex);
    }
}

/**
 * @brief 创建新的远程会话，并将其接入标签页与面板回调。
 * @param profile 当前会话对应的站点配置。
 * @param fileSystem 将要绑定到会话的远程文件系统实例。
 * @return 创建好的远程会话指针，失败时返回 nullptr。
 */
MainWindow::RemoteSession *MainWindow::createRemoteSession(const SiteProfile &profile, std::unique_ptr<RemoteFileSystem> fileSystem)
{
    if (m_remoteTabs == nullptr)
    {
        return nullptr;
    }

    auto session = std::make_unique<RemoteSession>();
    session->id = QString("%1-%2")
        .arg(QString::fromStdString(profile.id), QUuid::createUuid().toString(QUuid::WithoutBraces));
    session->profile = profile;
    session->fileSystem = std::shared_ptr<RemoteFileSystem>(std::move(fileSystem));
    session->connectionCanceled = std::make_shared<std::atomic_bool>(false);
    session->displayName = siteDisplayName(profile);
    session->fileTreeVisible = profile.fileTreeVisible;
    session->panel = new FilePanel(FilePanel::Mode::RemotePlaceholder, m_remoteTabs);
    session->panel->setFileTreeVisible(session->fileTreeVisible);
    session->panel->setFileTreeVisibilityRequestedHandler([this, sessionPtr = session.get()](bool visible) {
        setFileTreeVisibilityForSession(sessionPtr, visible);
    });
    session->panel->setObjectName("remotePanel");

    RemoteSession *sessionPtr = session.get();
#ifdef _WIN32
    const auto makeShellTransferCallbacks = [this, sessionPtr]() {
        ShellTransferCallbacks callbacks;
        const QPointer<MainWindow> shellWindow(this);
        const QString sessionId = sessionPtr->id;
        const QString sessionName = sessionPtr->displayName;
        callbacks.started = [shellWindow, sessionId, sessionName](
                                const QString &transferId,
                                const QString &name,
                                const QString &remotePath,
                                const ShellTransferParent &transferParent,
                                qint64 size,
                                const std::shared_ptr<std::atomic_bool> &canceled) {
            MainWindow *window = shellWindow.data();
            if (window == nullptr)
            {
                return;
            }
            QMetaObject::invokeMethod(window, [
                shellWindow,
                sessionId,
                sessionName,
                transferId,
                name,
                remotePath,
                transferParent,
                size,
                canceled]() {
                if (shellWindow == nullptr)
                {
                    return;
                }
                if (!transferParent.id.isEmpty()
                    && shellWindow->m_transferQueue.find(transferParent.id.toStdString()) == nullptr)
                {
                    TransferJob parentJob;
                    parentJob.id = transferParent.id.toStdString();
                    parentJob.name = transferParent.name.toStdString();
                    parentJob.kind = TransferJobKind::Directory;
                    parentJob.direction = TransferDirection::Download;
                    parentJob.status = TransferStatus::Running;
                    parentJob.localPath = QStringLiteral("资源管理器/桌面（由 Windows 决定）").toStdString();
                    parentJob.remotePath = transferParent.remotePath.toStdString();
                    parentJob.sessionId = sessionId.toStdString();
                    parentJob.sessionName = sessionName.toStdString();
                    parentJob.totalBytes = 0;
                    parentJob.transferredBytes = 0;
                    parentJob.startedAtMs = QDateTime::currentMSecsSinceEpoch();
                    parentJob.lastProgressAtMs = parentJob.startedAtMs;
                    parentJob.preparationFinished = true;
                    parentJob.externallyManaged = true;
                    shellWindow->m_transferQueue.enqueue(std::move(parentJob));
                }
                TransferJob job;
                job.id = transferId.toStdString();
                job.name = name.toStdString();
                job.kind = TransferJobKind::File;
                job.parentId = transferParent.id.toStdString();
                job.direction = TransferDirection::Download;
                job.status = TransferStatus::Running;
                job.localPath = QStringLiteral("资源管理器/桌面（由 Windows 决定）").toStdString();
                job.remotePath = remotePath.toStdString();
                job.sessionId = sessionId.toStdString();
                job.sessionName = sessionName.toStdString();
                job.totalBytes = size >= 0 ? size : -1;
                job.startedAtMs = QDateTime::currentMSecsSinceEpoch();
                job.lastProgressAtMs = job.startedAtMs;
                job.externallyManaged = true;
                shellWindow->m_transferQueue.enqueue(std::move(job));
                shellWindow->m_transferCancelFlags[transferId.toStdString()] = canceled;
                shellWindow->scheduleTransferTableRefresh();
            }, Qt::QueuedConnection);
        };
        callbacks.progressed = [shellWindow](
                                   const QString &transferId,
                                   std::int64_t transferredBytes,
                                   std::int64_t totalBytes) {
            MainWindow *window = shellWindow.data();
            if (window == nullptr)
            {
                return;
            }
            QMetaObject::invokeMethod(window, [shellWindow, transferId, transferredBytes, totalBytes]() {
                if (shellWindow != nullptr)
                {
                    shellWindow->handleTransferProgress(transferId, transferredBytes, totalBytes);
                }
            }, Qt::QueuedConnection);
        };
        callbacks.finished = [shellWindow](
                                 const QString &transferId,
                                 const RemoteOperationResult &result,
                                 bool canceled) {
            MainWindow *window = shellWindow.data();
            if (window == nullptr)
            {
                return;
            }
            QMetaObject::invokeMethod(window, [shellWindow, transferId, result, canceled]() {
                if (shellWindow == nullptr)
                {
                    return;
                }
                TransferJob *job = shellWindow->m_transferQueue.find(transferId.toStdString());
                if (job != nullptr)
                {
                    const bool wasCanceling = job->status == TransferStatus::Canceling
                        || job->status == TransferStatus::Canceled;
                    if (canceled || wasCanceling)
                    {
                        job->status = TransferStatus::Canceled;
                        job->errorMessage = "transfer canceled";
                    }
                    else if (result.success)
                    {
                        job->status = TransferStatus::Completed;
                        if (job->totalBytes >= 0)
                        {
                            job->transferredBytes = job->totalBytes;
                        }
                        job->errorMessage = result.message;
                    }
                    else
                    {
                        job->status = TransferStatus::Failed;
                        job->errorMessage = result.message;
                    }
                    job->finishedAtMs = QDateTime::currentMSecsSinceEpoch();
                    job->currentBytesPerSecond = 0.0;
                }
                shellWindow->m_transferCancelFlags.erase(transferId.toStdString());
                shellWindow->scheduleTransferTableRefresh();
            }, Qt::QueuedConnection);
        };
        return callbacks;
    };
#endif
    sessionPtr->panel->setRemoteSessionId(sessionPtr->id);
    sessionPtr->panel->setRemotePathRequestedHandler([this, sessionPtr](const QString &path, bool addToHistory) {
        loadRemotePath(*sessionPtr, path, addToHistory);
    });
    sessionPtr->panel->setRemoteRefreshRequestedHandler([this, sessionPtr]() {
        loadRemotePath(*sessionPtr,
            sessionPtr->currentPath.isEmpty() ? QString::fromStdString(sessionPtr->profile.defaultRemotePath) : sessionPtr->currentPath,
            false);
    });
    sessionPtr->panel->setRemoteCreateDirectoryRequestedHandler([this, sessionPtr](const QString &path) {
        createRemoteDirectory(*sessionPtr, path);
    });
    sessionPtr->panel->setRemoteCreateFileRequestedHandler([this, sessionPtr](const QString &path) {
        createRemoteFile(*sessionPtr, path);
    });
    sessionPtr->panel->setRemoteRemoveRequestedHandler([this, sessionPtr](const QString &path, bool isDirectory) {
        removeRemotePath(*sessionPtr, path, isDirectory ? FileItemType::Directory : FileItemType::File);
    });
    sessionPtr->panel->setRemoteRenameRequestedHandler([this, sessionPtr](const QString &sourcePath, const QString &targetPath) {
        renameRemotePath(*sessionPtr, sourcePath, targetPath);
    });
    sessionPtr->panel->setRemotePermissionsRequestedHandler([this, sessionPtr](const QString &path, int mode, bool recursive) {
        setRemotePermissions(*sessionPtr, path, mode, recursive);
    });
    sessionPtr->panel->setRemoteDownloadRequestedHandler([this, sessionPtr](const QString &remotePath, bool isDirectory) {
        if (isDirectory)
        {
            downloadRemotePath(*sessionPtr, remotePath);
            return;
        }
        downloadRemoteFile(*sessionPtr, remotePath);
    });
#ifdef _WIN32
    sessionPtr->panel->setRemoteShellDragRequestedHandler([this, sessionPtr, makeShellTransferCallbacks](const QList<RemoteTransferItem> &remoteItems) {
        if (sessionPtr->remoteShellDrag)
        {
            return;
        }
        if (!sessionPtr->connected || !sessionPtr->fileSystem)
        {
            showWarningMessage("无法拖出远程项目", "远程会话尚未连接，无法读取文件内容。");
            return;
        }

        const auto drag = std::make_shared<RemoteShellDrag>();
        sessionPtr->remoteShellDrag = drag;
        ++sessionPtr->activeRemoteOperationCount;
        beginBackgroundTask();
        QPointer<MainWindow> shellWindow(this);
        const QString sessionId = sessionPtr->id;
        const std::shared_ptr<RemoteFileSystem> fileSystem = sessionPtr->fileSystem;
        const ShellTransferCallbacks transferCallbacks = makeShellTransferCallbacks();
        auto fileProvider = [fileSystem, remoteItems, shellWindow, transferCallbacks, drag](std::vector<WindowsShellDragFile> &files) {
            if (shellWindow == nullptr || drag->released.load())
            {
                return false;
            }
            ShellPreparationResult prepared = prepareShellFilesBlocking(
                fileSystem,
                remoteItems,
                transferCallbacks);
            if (prepared.canceled)
            {
                return false;
            }
            if (!prepared.error.isEmpty())
            {
                MainWindow *window = shellWindow.data();
                if (window != nullptr)
                {
                    const QString errorMessage = prepared.error;
                    QMetaObject::invokeMethod(window, [shellWindow, errorMessage]() {
                        if (shellWindow != nullptr)
                        {
                            shellWindow->showWarningMessage(
                                "无法拖出远程项目",
                                QString("远程目录枚举失败：%1").arg(errorMessage));
                        }
                    }, Qt::QueuedConnection);
                }
                return false;
            }
            files = std::move(prepared.files);
            return !files.empty();
        };
        const auto finishDrag = [shellWindow, sessionId, drag]() {
            if (drag->released.exchange(true) || shellWindow == nullptr)
            {
                return;
            }
            if (RemoteSession *session = shellWindow->remoteSessionById(sessionId.toStdString()))
            {
                --session->activeRemoteOperationCount;
            }
            shellWindow->finishBackgroundTask();
        };
        const auto onReleased = [shellWindow, finishDrag]() {
            if (shellWindow != nullptr)
            {
                QMetaObject::invokeMethod(shellWindow.data(), finishDrag, Qt::QueuedConnection);
            }
        };
        const bool dragSucceeded = executeWindowsShellDrag(
            std::move(fileProvider),
            panel_shared::encodeRemoteTransferItems(remoteItems),
            onReleased);
        RemoteSession *currentSession = remoteSessionById(sessionId.toStdString());
        if (currentSession != nullptr && currentSession->remoteShellDrag == drag)
        {
            currentSession->remoteShellDrag.reset();
        }
        if (!dragSucceeded)
        {
            showWarningMessage("拖出失败", "无法启动 Windows 拖放操作。");
        }
        else if (!drag->internalMoveItems.isEmpty())
        {
            // 应用内移动只使用拖放路径，原生拖放结束后即可解除本次占用。
            finishDrag();
            if (!m_closePending && currentSession != nullptr && currentSession->connected
                && currentSession->fileSystem == fileSystem)
            {
                moveRemotePaths(*currentSession, drag->internalMoveItems, drag->internalMoveDirectory);
            }
        }
    });
#endif
    sessionPtr->panel->setRemoteEditRequestedHandler([this, sessionPtr](const QString &remotePath) {
        if (m_externalEditManager != nullptr)
        {
            m_externalEditManager->openRemoteFile(sessionPtr->id, remotePath);
        }
    });
    sessionPtr->panel->setRemoteEditActiveQuery([this, sessionPtr](const QString &remotePath) {
        return m_externalEditManager != nullptr
            && m_externalEditManager->isDocumentOpen(sessionPtr->id, remotePath);
    });
    sessionPtr->panel->setRemoteEditCloseRequestedHandler([this, sessionPtr](const QString &remotePath) {
        if (m_externalEditManager != nullptr)
        {
            m_externalEditManager->closeDocument(sessionPtr->id, remotePath);
        }
    });
    sessionPtr->panel->setClipboardCopyRequestedHandler(
#ifdef _WIN32
        [this, sessionPtr, makeShellTransferCallbacks](const QList<RemoteTransferItem> &remoteItems) {
#else
        [this, sessionPtr](const QList<RemoteTransferItem> &remoteItems) {
#endif
        if (remoteItems.isEmpty())
        {
            return;
        }
#ifdef _WIN32
        if (!sessionPtr->connected || !sessionPtr->fileSystem)
        {
            showWarningMessage("无法复制远程项目", "远程会话尚未连接，无法准备剪贴板数据。");
            return;
        }
        const ShellPreparationResult prepared = prepareShellFilesWithDialog(
            sessionPtr->fileSystem,
            remoteItems,
            makeShellTransferCallbacks(),
            this);
        if (prepared.canceled)
        {
            return;
        }
        if (!prepared.error.isEmpty())
        {
            showWarningMessage("无法复制远程项目", QString("远程目录枚举失败：%1").arg(prepared.error));
            return;
        }

        beginBackgroundTask();
        QPointer<MainWindow> shellWindow(this);
        auto onReleased = [shellWindow]() {
            if (shellWindow != nullptr)
            {
                QMetaObject::invokeMethod(shellWindow.data(), [shellWindow]() {
                    if (shellWindow != nullptr)
                    {
                        shellWindow->finishBackgroundTask();
                    }
                }, Qt::QueuedConnection);
            }
        };
        if (!setWindowsShellClipboard(
                prepared.files,
                panel_shared::encodeRemoteTransferItems(remoteItems),
                std::move(onReleased)))
        {
            showWarningMessage("复制失败", "无法设置 Windows 系统剪贴板。");
        }
#else
        auto *mimeData = new QMimeData();
        mimeData->setData(panel_shared::RemotePathMimeType, panel_shared::encodeRemoteTransferItems(remoteItems));
        QApplication::clipboard()->setMimeData(mimeData);
#endif
    });
    sessionPtr->panel->setClipboardPasteRequestedHandler([this, sessionPtr](const QString &targetDirectory) {
        const QMimeData *mimeData = QApplication::clipboard()->mimeData();
        if (mimeData == nullptr || !mimeData->hasUrls())
        {
            return;
        }
        QStringList paths;
        for (const QUrl &url : mimeData->urls())
        {
            if (url.isLocalFile() && QFileInfo::exists(url.toLocalFile()))
            {
                paths.append(QFileInfo(url.toLocalFile()).absoluteFilePath());
            }
        }
        uploadLocalPaths(*sessionPtr, paths, targetDirectory);
    });
    sessionPtr->panel->setLocalFilesDroppedOnRemoteHandler([this, sessionPtr](const QStringList &localPaths, const QString &targetDirectory) {
        uploadLocalPaths(*sessionPtr, localPaths, targetDirectory);
    });
    sessionPtr->panel->setRemoteFilesDroppedOnRemoteHandler([this, sessionPtr](const QList<RemoteTransferItem> &remoteItems, const QString &targetDirectory) {
        for (const RemoteTransferItem &item : remoteItems)
        {
            if (!item.sessionId.isEmpty() && item.sessionId != sessionPtr->id)
            {
                showWarningMessage("远程移动失败", "暂不支持跨远程会话直接移动，请先下载到本地再上传。");
                return;
            }
        }
#ifdef _WIN32
        if (const auto &drag = sessionPtr->remoteShellDrag)
        {
            drag->internalMoveItems = remoteItems;
            drag->internalMoveDirectory = targetDirectory;
            return;
        }
#endif
        moveRemotePaths(*sessionPtr, remoteItems, targetDirectory);
    });

    const int tabIndex = m_remoteTabs->addTab(sessionPtr->panel, QString("远程：%1").arg(sessionPtr->displayName));
    m_remoteTabs->setTabText(tabIndex, QString("远程：%1").arg(sessionPtr->displayName));
    installRemoteTabCloseButton(tabIndex);
    m_remoteTabs->setCurrentIndex(tabIndex);
    m_remotePanel = sessionPtr->panel;
    m_remoteSessions.push_back(std::move(session));
    updateFileTreeActionState();
    updateFileSplitterLayout();
    return sessionPtr;
}

/**
 * @brief 获取当前选中的远程会话。
 * @return 当前会话指针；若当前没有远程面板则返回 nullptr。
 */
MainWindow::RemoteSession *MainWindow::currentRemoteSession() const
{
    if (m_remoteTabs == nullptr)
    {
        return nullptr;
    }

    auto *panel = dynamic_cast<FilePanel *>(m_remoteTabs->currentWidget());
    return remoteSessionByPanel(panel);
}

/**
 * @brief 根据远程面板指针查找所属会话。
 * @param panel 远程面板实例。
 * @return 匹配到的远程会话；未找到时返回 nullptr。
 */
MainWindow::RemoteSession *MainWindow::remoteSessionByPanel(FilePanel *panel) const
{
    if (panel == nullptr)
    {
        return nullptr;
    }

    for (const auto &session : m_remoteSessions)
    {
        if (session->panel == panel)
        {
            return session.get();
        }
    }
    return nullptr;
}

/**
 * @brief 根据会话 id 查找远程会话。
 * @param sessionId 远程会话的稳定标识。
 * @return 匹配到的远程会话；未找到时返回 nullptr。
 */
MainWindow::RemoteSession *MainWindow::remoteSessionById(const std::string &sessionId) const
{
    for (const auto &session : m_remoteSessions)
    {
        if (session->id.toStdString() == sessionId)
        {
            return session.get();
        }
    }
    return nullptr;
}

/**
 * @brief 根据站点 id 查找其在站点列表中的索引。
 * @param siteId 站点稳定 id。
 * @return 找到则返回索引，未找到返回 -1。
 */
int MainWindow::siteIndexById(const std::string &siteId) const
{
    for (int index = 0; index < static_cast<int>(m_siteCatalog.sites().size()); ++index)
    {
        if (m_siteCatalog.sites().at(index).id == siteId)
        {
            return index;
        }
    }
    return -1;
}

/**
 * @brief 连接指定索引对应的站点，并可覆盖初始远程路径。
 * @param index 站点列表索引。
 * @param initialRemotePath 连接后优先打开的远程目录。
 */
void MainWindow::connectSiteAtIndex(int index, const QString &initialRemotePath)
{
    if (index < 0 || index >= static_cast<int>(m_siteCatalog.sites().size()))
    {
        const QString message = "站点不存在，无法连接。";
        appendLog("ERROR", message);
        statusBar()->showMessage(message);
        showWarningMessage("站点不存在", message);
        return;
    }

    try
    {
        showRemoteProfile(m_siteCatalog.sites().at(index), initialRemotePath);
    }
    catch (const std::exception &error)
    {
        const QString message = QString("打开站点“%1”失败：%2")
            .arg(siteDisplayName(m_siteCatalog.sites().at(index)), QString::fromUtf8(error.what()));
        appendLog("ERROR", message);
        showCriticalMessage("打开站点失败", message);
    }
}

/**
 * @brief 记录最近成功使用过的站点会话信息。
 * @param session 当前已连接并完成目录加载的会话。
 */
void MainWindow::recordRecentSession(const RemoteSession &session)
{
    if (session.profile.id.empty() || siteIndexById(session.profile.id) < 0)
    {
        return;
    }

    RecentSession recent;
    recent.siteId = session.profile.id;
    recent.lastRemotePath = session.currentPath.isEmpty() ? "/" : session.currentPath.toStdString();
    recent.displayName = session.displayName.toStdString();
    recent.lastOpenedAt = QDateTime::currentDateTime().toString(Qt::ISODate).toStdString();

    m_settings.recentSessions.erase(
        std::remove_if(m_settings.recentSessions.begin(), m_settings.recentSessions.end(), [&recent](const RecentSession &existing) {
            return existing.siteId == recent.siteId;
        }),
        m_settings.recentSessions.end());
    m_settings.recentSessions.insert(m_settings.recentSessions.begin(), recent);
    if (m_settings.recentSessions.size() > 10)
    {
        m_settings.recentSessions.resize(10);
    }
    saveSettings();
}

/**
 * @brief 删除指定站点的最近会话记录。
 * @param siteId 站点 id。
 */
void MainWindow::removeRecentSession(const std::string &siteId)
{
    const auto oldSize = m_settings.recentSessions.size();
    m_settings.recentSessions.erase(
        std::remove_if(m_settings.recentSessions.begin(), m_settings.recentSessions.end(), [&siteId](const RecentSession &recent) {
            return recent.siteId == siteId;
        }),
        m_settings.recentSessions.end());
    if (m_settings.recentSessions.size() == oldSize)
    {
        return;
    }

    saveSettings();
    appendLog("INFO", QString("已删除最近会话记录：%1").arg(QString::fromStdString(siteId)));
}

/**
 * @brief 清空全部最近会话记录。
 */
void MainWindow::clearRecentSessions()
{
    if (m_settings.recentSessions.empty())
    {
        return;
    }

    if (!m_dialogsSuppressedForTesting
        && QMessageBox::question(this, "清空最近会话", "确定清空全部最近会话记录吗？") != QMessageBox::Yes)
    {
        return;
    }

    m_settings.recentSessions.clear();
    saveSettings();
    appendLog("INFO", "已清空最近会话记录");
}

/**
 * @brief 从最近会话记录恢复连接。
 * @param siteId 最近会话引用的站点 id。
 * @param lastRemotePath 最近一次打开的远程目录。
 */
void MainWindow::connectRecentSession(const std::string &siteId, const QString &lastRemotePath)
{
    const int index = siteIndexById(siteId);
    if (index < 0)
    {
        const QString message = "最近会话引用的站点已删除，无法连接。";
        appendLog("WARN", message);
        statusBar()->showMessage(message);
        showWarningMessage("站点不存在", message);
        return;
    }

    connectSiteAtIndex(index, lastRemotePath);
}

void MainWindow::fillQuickConnectFromSite(const SiteProfile &profile)
{
    const int protocolIndex = findProtocolIndex(m_protocolCombo, profile.protocol);
    if (protocolIndex >= 0)
    {
        m_protocolCombo->setCurrentIndex(protocolIndex);
    }
    m_hostEdit->setText(QString::fromStdString(profile.host));
    m_portEdit->setText(QString::number(profile.port));
    m_userEdit->setText(QString::fromStdString(profile.username));
    m_passwordEdit->setText(QString::fromStdString(profile.password));
    m_remotePathEdit->setText(QString::fromStdString(profile.defaultRemotePath.empty() ? "/" : profile.defaultRemotePath));
    appendLog("INFO", QString("已填充站点：%1").arg(siteDisplayName(profile)));
}

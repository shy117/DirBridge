#include "ui/MainWindow.h"

#ifdef _WIN32
#include "platform/windows/WindowsShellDataObject.h"
#endif

#include "logging/AppLogger.h"
#include "protocol/CurlRemoteFileSystem.h"
#include "core/TransferManager.h"
#include "ui/TerminalWidget.h"
#include "ui/ExternalEditManager.h"
#include "ui/FilePanel.h"
#include "ui/panel_shared.h"
#include "ui/window_shared.h"
#include "terminal/SshTerminalManager.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QCloseEvent>
#include <QDateTime>
#include <QDockWidget>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QFrame>
#include <QHeaderView>
#include <QIcon>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMetaObject>
#include <QPoint>
#include <QPointer>
#include <QPushButton>
#include <QProgressBar>
#include <QSplitter>
#include <QStatusBar>
#include <QStandardPaths>
#include <QTabWidget>
#include <QTabBar>
#include <QThread>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QWidget>

#include <spdlog/spdlog.h>

namespace window_shared
{
/**
 * @brief 将底层远程后端错误转换为简洁的中文用户提示。
 * @param detail 后端错误详情，通常会写入日志用于诊断。
 * @return 适合用于消息框和状态标签的简短文本。
 */
QString userFacingRemoteError(const QString &detail)
{
    if (detail.contains("already exists", Qt::CaseInsensitive)
        || detail.contains("already exist", Qt::CaseInsensitive)
        || detail.contains("file exists", Qt::CaseInsensitive)
        || detail.contains("target item already exists", Qt::CaseInsensitive))
    {
        return "目标项目已存在，请使用其他名称。";
    }
    if (detail.contains("directory is not empty", Qt::CaseInsensitive)
        || detail.contains("not empty", Qt::CaseInsensitive))
    {
        return "目录非空，请先清理目录内容。";
    }
    if (detail.contains("permission denied", Qt::CaseInsensitive)
        || detail.contains("access denied", Qt::CaseInsensitive)
        || detail.contains("operation not permitted", Qt::CaseInsensitive)
        || detail.contains("write-protected", Qt::CaseInsensitive))
    {
        return "权限不足，请检查账号权限或目标目录权限。";
    }
    if (detail.contains("no such file", Qt::CaseInsensitive)
        || detail.contains("no such directory", Qt::CaseInsensitive)
        || (detail.contains("not found", Qt::CaseInsensitive)
            && !detail.contains("host not found", Qt::CaseInsensitive))
        || detail.contains("does not exist", Qt::CaseInsensitive)
        || detail.contains("parent directory does not exist", Qt::CaseInsensitive))
    {
        return "文件或目录不存在，请检查目标路径。";
    }
    if (detail.contains("name is empty", Qt::CaseInsensitive)
        || detail.contains("invalid name", Qt::CaseInsensitive)
        || detail.contains("invalid path", Qt::CaseInsensitive)
        || detail.contains("path is invalid", Qt::CaseInsensitive)
        || detail.contains("bad path", Qt::CaseInsensitive)
        || detail.contains("couldn't parse url", Qt::CaseInsensitive)
        || detail.contains("cannot contain", Qt::CaseInsensitive))
    {
        return "名称或路径无效，请检查输入内容。";
    }
    if (detail.contains("not implemented", Qt::CaseInsensitive)
        || detail.contains("not supported", Qt::CaseInsensitive)
        || detail.contains("unsupported", Qt::CaseInsensitive)
        || detail.contains("unknown command", Qt::CaseInsensitive)
        || detail.contains("command not understood", Qt::CaseInsensitive))
    {
        return "服务器不支持此操作。";
    }
    if (detail.contains("Connection timed out", Qt::CaseInsensitive))
    {
        return "连接超时，请检查主机地址、端口、网络或服务器状态。";
    }
    if (detail.contains("Could not resolve host", Qt::CaseInsensitive))
    {
        return "无法解析主机地址，请检查主机名是否正确。";
    }
    if (detail.contains("Couldn't connect", Qt::CaseInsensitive)
        || detail.contains("Failed to connect", Qt::CaseInsensitive))
    {
        return "无法连接服务器，请检查地址、端口和网络连通性。";
    }
    if (detail.contains("Authentication", Qt::CaseInsensitive)
        || detail.contains("Login denied", Qt::CaseInsensitive)
        || detail.contains("invalid credentials", Qt::CaseInsensitive)
        || detail.contains("wrong password", Qt::CaseInsensitive)
        || detail.contains("could not authenticate", Qt::CaseInsensitive))
    {
        return "认证失败，请检查用户名、密码或认证配置。";
    }
    if (detail.trimmed().isEmpty())
    {
        return "远程操作失败。";
    }
    return "远程操作失败，请检查连接信息；详细错误已写入日志。";
}

std::string makeSiteId(const SiteProfile &profile)
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();

    std::string host = profile.host.empty() ? "site" : profile.host;
    std::replace(host.begin(), host.end(), '.', '-');
    std::replace(host.begin(), host.end(), ':', '-');
    return toString(profile.protocol) + "-" + host + "-" + std::to_string(millis);
}

int findProtocolIndex(QComboBox *combo, RemoteProtocol protocol)
{
    return combo->findText(protocolText(protocol), Qt::MatchFixedString);
}

QString joinRemotePath(const QString &directory, const QString &name)
{
    QString path = directory.isEmpty() ? "/" : directory;
    if (!path.endsWith('/'))
    {
        path.append('/');
    }
    return path + name;
}

QString remoteBaseName(const QString &path)
{
    QString normalized = path;
    while (normalized.size() > 1 && normalized.endsWith('/'))
    {
        normalized.chop(1);
    }

    const int slashIndex = normalized.lastIndexOf('/');
    return slashIndex < 0 ? normalized : normalized.mid(slashIndex + 1);
}

bool isSameOrDescendantRemotePath(QString parent, QString candidate)
{
    while (parent.size() > 1 && parent.endsWith('/'))
    {
        parent.chop(1);
    }
    while (candidate.size() > 1 && candidate.endsWith('/'))
    {
        candidate.chop(1);
    }

    return candidate == parent || candidate.startsWith(parent + '/');
}

std::string makeTransferJobId(const QString &prefix)
{
    static std::atomic_uint counter = 0;
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return prefix.toStdString() + "-" + std::to_string(millis) + "-" + std::to_string(++counter);
}

std::int64_t currentEpochMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

QString transferDirectionText(TransferDirection direction)
{
    switch (direction)
    {
    case TransferDirection::Upload:
        return "上传";
    case TransferDirection::Download:
        return "下载";
    }

    return "上传";
}

QString transferStatusText(TransferStatus status)
{
    switch (status)
    {
    case TransferStatus::Preparing:
        return "准备中";
    case TransferStatus::Pending:
        return "等待中";
    case TransferStatus::Running:
        return "进行中";
    case TransferStatus::Completed:
        return "已完成";
    case TransferStatus::Failed:
        return "失败";
    case TransferStatus::Canceled:
        return "已取消";
    case TransferStatus::Canceling:
        return "取消中";
    }

    return "等待中";
}

QString transferSizeText(std::int64_t bytes)
{
    if (bytes < 0)
    {
        return "";
    }

    static const QStringList units = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unitIndex = 0;
    while (value >= 1024.0 && unitIndex < units.size() - 1)
    {
        value /= 1024.0;
        ++unitIndex;
    }

    if (unitIndex == 0)
    {
        return QString("%1 %2").arg(bytes).arg(units.at(unitIndex));
    }

    return QString("%1 %2").arg(value, 0, 'f', 1).arg(units.at(unitIndex));
}

QString transferSpeedText(double bytesPerSecond)
{
    if (bytesPerSecond <= 0.0)
    {
        return {};
    }

    static const QStringList units = {"B/s", "KB/s", "MB/s", "GB/s", "TB/s"};
    double value = bytesPerSecond;
    int unitIndex = 0;
    while (value >= 1024.0 && unitIndex < units.size() - 1)
    {
        value /= 1024.0;
        ++unitIndex;
    }

    if (unitIndex == 0)
    {
        return QString("%1 %2").arg(static_cast<qint64>(value)).arg(units.at(unitIndex));
    }
    return QString("%1 %2").arg(value, 0, 'f', 1).arg(units.at(unitIndex));
}

QString transferDurationText(std::int64_t milliseconds)
{
    if (milliseconds <= 0)
    {
        return {};
    }

    const qint64 totalSeconds = std::max<qint64>(1, milliseconds / 1000);
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;
    if (hours > 0)
    {
        return QString("%1 时 %2 分").arg(hours).arg(minutes, 2, 10, QChar('0'));
    }
    if (minutes > 0)
    {
        return QString("%1 分 %2 秒").arg(minutes).arg(seconds, 2, 10, QChar('0'));
    }
    return QString("%1 秒").arg(seconds);
}

QString transferRemainingText(const TransferJob &job)
{
    if (job.status != TransferStatus::Running
        || job.currentBytesPerSecond <= 0.0
        || job.totalBytes <= 0)
    {
        return {};
    }

    const std::int64_t remainingBytes = std::max<std::int64_t>(0, job.totalBytes - job.transferredBytes);
    if (remainingBytes <= 0)
    {
        return {};
    }
    return transferDurationText(static_cast<std::int64_t>((remainingBytes / job.currentBytesPerSecond) * 1000.0));
}

QString transferElapsedText(const TransferJob &job)
{
    if (job.startedAtMs <= 0)
    {
        return {};
    }
    const std::int64_t end = job.finishedAtMs > 0 ? job.finishedAtMs : currentEpochMillis();
    return transferDurationText(end - job.startedAtMs);
}

QString transferSizeProgressText(const TransferJob &job)
{
    if (job.totalBytes > 0)
    {
        return QString("%1/%2")
            .arg(transferSizeText(std::max<std::int64_t>(0, job.transferredBytes)))
            .arg(transferSizeText(job.totalBytes));
    }
    return transferSizeText(job.totalBytes);
}

QString transferMessageText(const TransferJob &job)
{
    const QString message = QString::fromStdString(job.errorMessage).trimmed();
    if (message.isEmpty())
    {
        return {};
    }
    if (message == "upload succeeded")
    {
        return "上传成功";
    }
    if (message == "download succeeded")
    {
        return "下载成功";
    }
    if (message == "transfer canceled")
    {
        return "传输已取消";
    }
    if (message == "remote session is not available")
    {
        return "远程会话不可用";
    }
    if (message == "unsupported transfer direction")
    {
        return "不支持的传输方向";
    }
    if (message.contains("failed", Qt::CaseInsensitive)
        || message.contains("not found", Qt::CaseInsensitive)
        || message.contains("cannot", Qt::CaseInsensitive)
        || message.contains("missing", Qt::CaseInsensitive))
    {
        return QString("传输失败：%1").arg(message);
    }

    return message;
}

QStringList ancestorRemoteDirectories(QString path)
{
    if (path.isEmpty())
    {
        path = "/";
    }
    if (!path.startsWith('/'))
    {
        path.prepend('/');
    }
    while (path.size() > 1 && path.endsWith('/'))
    {
        path.chop(1);
    }

    QStringList directories;
    directories << "/";
    QString accumulated;
    const QStringList parts = path.split('/', Qt::SkipEmptyParts);
    for (const QString &part : parts)
    {
        accumulated += "/" + part;
        directories << accumulated;
    }
    directories.removeDuplicates();
    return directories;
}

} // namespace window_shared

using namespace window_shared;

namespace
{
QString externalEditStateLabel(ExternalEditState state)
{
    switch (state)
    {
    case ExternalEditState::Downloading:
        return "正在准备编辑";
    case ExternalEditState::DownloadFailed:
        return "下载失败";
    case ExternalEditState::OpenFailed:
        return "无法打开编辑器";
    case ExternalEditState::EditingClean:
        return "正在编辑（已同步）";
    case ExternalEditState::PendingUpload:
        return "等待同步";
    case ExternalEditState::Uploading:
        return "正在同步";
    case ExternalEditState::UploadFailed:
        return "同步失败";
    case ExternalEditState::Conflict:
        return "远程文件已变化";
    case ExternalEditState::Closed:
        return "已停止编辑";
    }
    return {};
}
}

MainWindow::MainWindow(const DependencyCheckResult &dependencyCheck, QWidget *parent, const QString &previewDirectory)
    : QMainWindow(parent)
    , m_previewDirectory(previewDirectory)
    , m_siteCatalog(!previewDirectory.isEmpty()
          ? std::filesystem::u8path(QDir(previewDirectory).filePath("config/sites.json").toStdString())
          : dependencyCheck.siteConfigPath.empty()
              ? SiteStore::defaultPath()
              : std::filesystem::path(dependencyCheck.siteConfigPath))
    , m_settingsStore(m_siteCatalog.path().parent_path() / "settings.json")
{
    setWindowTitle("DirBridge");
    setWindowIcon(QIcon(":/icons/app/dirbridge.ico"));
    resize(1380, 820);

    loadSites();
    loadSettings();
    connect(&m_siteCatalog, &SiteCatalog::changed, this, [this]() {
        for (const auto &session : m_remoteSessions)
        {
            if (const SiteProfile *site = m_siteCatalog.find(QString::fromStdString(session->profile.id)))
            {
                session->profile.group = site->group;
            }
        }
    });
    connect(&m_siteCatalog, &SiteCatalog::siteRemoved, this, [this](const QString &id) {
        removeRecentSession(id.toStdString());
    });
    setupCentralWorkspace(dependencyCheck);
    if (m_previewDirectory.isEmpty())
    {
        setupSshTerminalManager();
    }
    ExternalEditManager::Callbacks externalEditCallbacks;
    externalEditCallbacks.resolveFileSystem = [this](const QString &sessionId) {
        RemoteSession *session = remoteSessionById(sessionId.toStdString());
        return session != nullptr && session->connected ? session->fileSystem : std::shared_ptr<RemoteFileSystem>();
    };
    externalEditCallbacks.canStartRemoteOperation = [this](const QString &sessionId) {
        RemoteSession *session = remoteSessionById(sessionId.toStdString());
        return !m_closePending
            && session != nullptr
            && session->connected
            && session->fileSystem != nullptr
            && !hasRunningTransferForSession(session->id);
    };
    externalEditCallbacks.beginBackgroundTask = [this]() {
        beginBackgroundTask();
    };
    externalEditCallbacks.finishBackgroundTask = [this]() {
        finishBackgroundTask();
    };
    externalEditCallbacks.showWarning = [this](const QString &title, const QString &message) {
        showWarningMessage(title, message);
    };
    externalEditCallbacks.stateChanged = [this](const QString &sessionId, const QString &remotePath, ExternalEditState state) {
        appendLog("INFO", QString("远程编辑状态：[%1] %2 — %3")
            .arg(sessionId, remotePath, externalEditStateLabel(state)));
    };
    externalEditCallbacks.remoteFileSynchronized = [this](const QString &sessionId, const QString &) {
        RemoteSession *session = remoteSessionById(sessionId.toStdString());
        if (session != nullptr && session->connected && !session->currentPath.isEmpty())
        {
            loadRemotePath(*session, session->currentPath, false);
        }
    };
    const QString editorCacheRoot = m_previewDirectory.isEmpty()
        ? QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) : m_previewDirectory;
    m_externalEditManager = std::make_unique<ExternalEditManager>(
        std::filesystem::path((editorCacheRoot.isEmpty() ? QDir::homePath() : editorCacheRoot).toStdWString()) / "editor-cache",
        std::move(externalEditCallbacks),
        this);
    setupMenuBar();
    setupToolBar();
    setupQuickConnectBar();
    populateSessionManager();
    updateRemoteConnectionActions();

    if (!m_previewDirectory.isEmpty())
    {
        setupUiPreview();
        return;
    }

    appendLog("INFO", "DirBridge UI started");
    appendLog("INFO", QString("site config: %1").arg(QString::fromStdString(m_siteCatalog.path().string())));
    appendLog("INFO", QString("user settings: %1").arg(QString::fromStdString(m_settingsStore.path().string())));
    appendLog("INFO", QString("libcurl ready=%1, JSON ready=%2, logging ready=%3")
        .arg(dependencyCheck.curl.hasFtp && dependencyCheck.curl.hasSftp ? "yes" : "no")
        .arg(dependencyCheck.jsonReady ? "yes" : "no")
        .arg(dependencyCheck.loggingReady && dependencyCheck.siteStoreReady ? "yes" : "no"));

    const bool startupReady = dependencyCheck.curl.hasFtp
        && dependencyCheck.curl.hasSftp
        && dependencyCheck.jsonReady
        && dependencyCheck.loggingReady
        && dependencyCheck.siteStoreReady;
    statusBar()->showMessage(startupReady ? "就绪" : "启动检查发现异常，请查看日志。");
}

void MainWindow::setupUiPreview()
{
    setWindowTitle("DirBridge - 界面样式预览");
    SiteProfile site;
    site.id = "style-preview";
    site.name = "模拟站点";
    site.group = "演示站点";
    site.host = "preview.test";
    site.username = "demo";
    site.defaultRemotePath = "/home/testuser/remote_test";
    m_siteCatalog.storeSite(site);
    fillQuickConnectFromSite(site);
    showRemoteProfile(site);

    TransferJob job;
    job.id = "preview-upload";
    job.name = "设计说明.txt";
    job.direction = TransferDirection::Upload;
    job.status = TransferStatus::Completed;
    job.localPath = QDir(m_previewDirectory).filePath("设计说明.txt").toStdString();
    job.remotePath = site.defaultRemotePath + "/设计说明.txt";
    job.sessionName = site.name;
    job.totalBytes = 4096;
    job.transferredBytes = job.totalBytes;
    job.startedAtMs = currentEpochMillis() - 1500;
    job.finishedAtMs = currentEpochMillis();
    enqueueTransferJob(job);
    appendLog("INFO", "界面样式预览已启动。");
    appendLog("WARN", "当前使用模拟站点。");
    appendLog("ERROR", "示例日志：任务已取消。");

    auto *terminal = new TerminalWidget(m_terminalTabs);
    terminal->setStatus("界面预览 · 模拟终端");
    m_terminalTabs->addTab(terminal, "模拟终端");
    connect(m_terminalTabs, &QTabWidget::tabCloseRequested, terminal, [this, terminal](int index) {
        if (m_terminalTabs->widget(index) == terminal)
        {
            m_terminalTabs->removeTab(index);
            terminal->deleteLater();
        }
    });
}

MainWindow::~MainWindow() = default;

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_transferConflictDialogActive)
    {
        event->ignore();
        return;
    }

    if (m_closeReady)
    {
        event->accept();
        return;
    }

    if (!m_closePending)
    {
        m_closePending = true;
        setEnabled(false);
#ifdef _WIN32
        // 只释放仍由 DirBridge 设置的虚拟文件剪贴板，不影响用户后来复制的其他内容。
        clearWindowsShellClipboard();
#endif
        cancelActiveTransfersForClose();
        if (m_sshTerminalManager != nullptr)
        {
            m_sshTerminalManager->beginShutdown();
        }
        statusBar()->showMessage("正在停止后台任务后退出…");
    }

    if (m_activeBackgroundTaskCount > 0
        || (m_sshTerminalManager != nullptr
            && m_sshTerminalManager->sessionCount() > 0))
    {
        event->ignore();
        return;
    }

    m_closeReady = true;
    event->accept();
}

void MainWindow::beginBackgroundTask()
{
    ++m_activeBackgroundTaskCount;
}

void MainWindow::finishBackgroundTask()
{
    if (m_activeBackgroundTaskCount <= 0)
    {
        return;
    }

    --m_activeBackgroundTaskCount;
    if (m_closePending && m_activeBackgroundTaskCount == 0
        && (m_sshTerminalManager == nullptr
            || m_sshTerminalManager->sessionCount() == 0))
    {
        QTimer::singleShot(0, this, [this]() {
            close();
        });
    }
}

void MainWindow::cancelActiveTransfersForClose()
{
    for (const auto &[jobId, cancelFlag] : m_transferCancelFlags)
    {
        Q_UNUSED(jobId);
        if (cancelFlag != nullptr)
        {
            cancelFlag->store(true);
        }
    }

    for (const TransferJob &job : m_transferQueue.jobs())
    {
        if (job.status == TransferStatus::Preparing
            || job.status == TransferStatus::Pending
            || job.status == TransferStatus::Running)
        {
            m_transferQueue.cancel(job.id, "应用正在退出");
        }
    }
    refreshTransferTable();
}

void MainWindow::setRemoteFileSystemForTesting(std::unique_ptr<RemoteFileSystem> remoteFileSystem)
{
    if (remoteFileSystem == nullptr)
    {
        return;
    }

    m_testingRemoteFileSystem = std::move(remoteFileSystem);
}

void MainWindow::uploadLocalFileForTesting(const QString &localPath)
{
    uploadLocalFile(localPath);
}

void MainWindow::uploadLocalPathForTesting(const QString &localPath)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr)
    {
        uploadLocalPath(*session, localPath);
    }
}

void MainWindow::saveSiteForTesting(const SiteProfile &profile)
{
    m_siteCatalog.storeSite(profile);
}

bool MainWindow::removeSiteForTesting(const std::string &siteId)
{
    return m_siteCatalog.removeSite(QString::fromStdString(siteId));
}

bool MainWindow::createSiteGroupForTesting(const QString &groupName)
{
    return m_siteCatalog.createGroup(groupName);
}

bool MainWindow::deleteSiteGroupForTesting(const QString &groupName)
{
    return m_siteCatalog.removeGroup(groupName);
}

bool MainWindow::removeRecentSessionForTesting(const std::string &siteId)
{
    const auto oldSize = m_settings.recentSessions.size();
    removeRecentSession(siteId);
    return m_settings.recentSessions.size() != oldSize;
}

void MainWindow::clearRecentSessionsForTesting()
{
    clearRecentSessions();
}

bool MainWindow::renameSiteGroupForTesting(const QString &oldGroup, const QString &newGroup)
{
    return m_siteCatalog.renameGroup(oldGroup, newGroup);
}

void MainWindow::downloadRemoteFileForTesting(const QString &remotePath)
{
    downloadRemoteFile(remotePath);
}

void MainWindow::downloadRemotePathForTesting(const QString &remotePath)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr)
    {
        downloadRemotePath(*session, remotePath);
    }
}

void MainWindow::removeRemotePathForTesting(const QString &path)
{
    removeRemotePath(path);
}

void MainWindow::setRemotePermissionsForTesting(const QString &path, int mode, bool recursive)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr)
    {
        setRemotePermissions(*session, path, mode, recursive);
    }
}

void MainWindow::moveRemotePathsForTesting(const QStringList &sourcePaths, const QString &targetDirectory)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr)
    {
        QList<RemoteTransferItem> sourceItems;
        for (const QString &sourcePath : sourcePaths)
        {
            FileItem sourceItem;
            if (remotePathExists(*session, sourcePath, &sourceItem))
            {
                RemoteTransferItem transferItem;
                transferItem.path = sourcePath;
                transferItem.sessionId = session->id;
                transferItem.name = QString::fromStdString(sourceItem.name);
                transferItem.size = sourceItem.size;
                transferItem.isDirectory = sourceItem.type == FileItemType::Directory;
                sourceItems.append(std::move(transferItem));
            }
        }
        moveRemotePaths(*session, sourceItems, targetDirectory);
    }
}

void MainWindow::setDialogsSuppressedForTesting(bool suppressed)
{
    m_dialogsSuppressedForTesting = suppressed;
    if (m_localPanel != nullptr)
    {
        m_localPanel->setDialogsSuppressedForTesting(suppressed);
    }
}

void MainWindow::setLocalPathForTesting(const QString &path)
{
    if (m_localPanel != nullptr)
    {
        m_localPanel->setLocalPathForTesting(path);
    }
}

void MainWindow::editRemoteFileForTesting(const QString &remotePath)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr && m_externalEditManager != nullptr)
    {
        m_externalEditManager->openRemoteFile(session->id, remotePath);
    }
}

void MainWindow::closeRemoteEditForTesting(const QString &remotePath)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr && m_externalEditManager != nullptr)
    {
        m_externalEditManager->closeDocument(session->id, remotePath);
    }
}

void MainWindow::setCurrentRemoteFileTreeVisibleForTesting(bool visible)
{
    setFileTreeVisibilityForSession(currentRemoteSession(), visible);
}

void MainWindow::setExternalEditorLauncherForTesting(std::function<bool(const QString &)> launcher)
{
    if (m_externalEditManager != nullptr)
    {
        m_externalEditManager->setExternalFileLauncher(std::move(launcher));
    }
}

void MainWindow::showWarningMessage(const QString &title, const QString &message)
{
    if (m_dialogsSuppressedForTesting)
    {
        appendLog("WARN", QString("%1：%2").arg(title, message));
        return;
    }

    QMessageBox::warning(this, title, message);
}

void MainWindow::showCriticalMessage(const QString &title, const QString &message)
{
    if (m_dialogsSuppressedForTesting)
    {
        appendLog("ERROR", QString("%1：%2").arg(title, message));
        return;
    }

    QMessageBox::critical(this, title, message);
}

void MainWindow::loadSites()
{
    try
    {
        m_siteCatalog.load();
    }
    catch (const std::exception &error)
    {
        appendLog("ERROR", QString("加载站点配置失败：%1").arg(error.what()));
    }
}

void MainWindow::saveSiteFileTreeVisibility(const std::vector<std::string> &ids, bool visible)
{
    try
    {
        m_siteCatalog.setFileTreeVisible(ids, visible);
    }
    catch (const std::exception &error)
    {
        appendLog("ERROR", QString("保存站点配置失败：%1").arg(error.what()));
        showCriticalMessage("保存站点配置失败", error.what());
    }
}

void MainWindow::loadSettings()
{
    try
    {
        m_settings = m_settingsStore.load();
    }
    catch (const std::exception &error)
    {
        m_settings = {};
        appendLog("ERROR", QString("加载用户设置失败：%1").arg(error.what()));
    }
}

void MainWindow::saveSettings()
{
    try
    {
        m_settingsStore.save(m_settings);
        populateSessionManager();
    }
    catch (const std::exception &error)
    {
        appendLog("ERROR", QString("保存用户设置失败：%1").arg(error.what()));
        showCriticalMessage("保存用户设置失败", error.what());
    }
}

bool MainWindow::hasConnectingRemoteSession() const
{
    return std::any_of(m_remoteSessions.begin(), m_remoteSessions.end(), [](const std::unique_ptr<RemoteSession> &session) {
        return session != nullptr && session->connecting;
    });
}

void MainWindow::appendLog(const QString &level, const QString &message)
{
    if (m_logView != nullptr)
    {
        auto *item = new QTreeWidgetItem(m_logView, {
            QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"),
            level,
            message
        });
        m_logView->addTopLevelItem(item);
        m_logView->scrollToItem(item);
    }

    auto logger = AppLogger::get();
    if (logger == nullptr)
    {
        return;
    }

    const std::string text = message.toStdString();
    if (level == "ERROR")
    {
        logger->error(text);
    }
    else if (level == "WARN")
    {
        logger->warn(text);
    }
    else
    {
        logger->info(text);
    }
    logger->flush();
}

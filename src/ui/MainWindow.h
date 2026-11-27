#ifndef DIRBRIDGE_UI_MAINWINDOW_H
#define DIRBRIDGE_UI_MAINWINDOW_H

#include <QMainWindow>
#include <QList>
#include <QPoint>
#include <QStringList>

#include <memory>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "config/SiteProfile.h"
#include "config/SettingsStore.h"
#include "ui/SiteCatalog.h"
#include "core/DependencyCheck.h"
#include "core/RemoteFileSystem.h"
#include "core/TransferJob.h"
#include "core/TransferQueue.h"

class QComboBox;
class QDockWidget;
class QFileInfo;
class QLabel;
class QLineEdit;
class QPushButton;
class QAction;
class QCloseEvent;
class QSplitter;
class QTabWidget;
class QThread;
class QToolButton;
class QTreeWidget;
class QTreeWidgetItem;
class ExternalEditManager;
class FilePanel;
struct RemoteTransferItem;
class TerminalWidget;
class SessionManagerWidget;
class TransferConflictDialog;
namespace dirbridge::terminal {
class SshTerminalManager;
}

class MainWindow : public QMainWindow
{
public:
    /**
     * @brief 构建主应用窗口并初始化界面状态。
     * @param dependencyCheck 启动依赖检查结果，用于展示环境状态。
     * @param parent 可选的 Qt 父部件。
     * @param previewDirectory 非空时使用此隔离目录和模拟站点进行界面预览。
     */
    explicit MainWindow(const DependencyCheckResult &dependencyCheck, QWidget *parent = nullptr,
                        const QString &previewDirectory = {});
    ~MainWindow() override;

    /**
     * @brief 为自动化 UI 测试替换远程文件系统后端。
     * @param remoteFileSystem 后续远程操作要使用的后端实例。
     */
    void setRemoteFileSystemForTesting(std::unique_ptr<RemoteFileSystem> remoteFileSystem);

    /**
     * @brief 为自动化 UI 测试触发标准的单文件上传流程。
     * @param localPath 要上传到当前远程目录的本地文件路径。
     */
    void uploadLocalFileForTesting(const QString &localPath);

    /**
     * @brief 为自动化 UI 测试触发标准的文件或目录上传流程。
     * @param localPath 要上传到当前远程目录的本地文件或目录路径。
     */
    void uploadLocalPathForTesting(const QString &localPath);

    /**
     * @brief 为自动化 UI 测试触发标准的单文件下载流程。
     * @param remotePath 要下载到当前本地目录的远程文件路径。
     */
    void downloadRemoteFileForTesting(const QString &remotePath);

    /**
     * @brief 为自动化 UI 测试触发标准的文件或目录下载流程。
     * @param remotePath 要下载到当前本地目录的远程文件或目录路径。
     */
    void downloadRemotePathForTesting(const QString &remotePath);

    /**
     * @brief 为自动化 UI 测试触发远程文件外部编辑流程。
     * @param remotePath 当前会话中的远程文件绝对路径。
     */
    void editRemoteFileForTesting(const QString &remotePath);
    void closeRemoteEditForTesting(const QString &remotePath);
    void setCurrentRemoteFileTreeVisibleForTesting(bool visible);

    /**
     * @brief 为自动化 UI 测试替换外部编辑器启动行为。
     * @param launcher 接收缓存文件路径并返回是否成功打开的回调。
     */
    void setExternalEditorLauncherForTesting(std::function<bool(const QString &)> launcher);

    /**
     * @brief 为自动化 UI 清理触发标准的远程删除流程。
     * @param path 要删除的远程文件或空目录路径。
     */
    void removeRemotePathForTesting(const QString &path);

    /**
     * @brief 为自动化 UI 测试触发远程权限修改流程。
     */
    void setRemotePermissionsForTesting(const QString &path, int mode, bool recursive = false);

    /**
     * @brief 为自动化 UI 测试触发标准的远程移动流程。
     * @param sourcePaths 待移动的远程源路径列表。
     * @param targetDirectory 目标远程目录。
     */
    void moveRemotePathsForTesting(const QStringList &sourcePaths, const QString &targetDirectory);

    /**
     * @brief 在自动化测试期间启用或禁用模态消息框。
     * @param suppressed 为 true 时抑制模态对话框。
     */
    void setDialogsSuppressedForTesting(bool suppressed);

    /**
     * @brief 在自动化测试中将本地文件面板切换到指定目录。
     * @param path 作为当前下载目标的本地目录路径。
     */
    void setLocalPathForTesting(const QString &path);

    /**
     * @brief 在自动化 UI 测试中保存或更新站点配置。
     * @param profile 要新增或按 id 替换的站点配置。
     */
    void saveSiteForTesting(const SiteProfile &profile);

    /**
     * @brief 在自动化 UI 测试中删除已保存站点。
     * @param siteId 要删除的稳定站点 id。
     * @return 删除成功时返回 true。
     */
    bool removeSiteForTesting(const std::string &siteId);

    /**
     * @brief 在自动化 UI 测试中创建独立站点分组。
     */
    bool createSiteGroupForTesting(const QString &groupName);

    /**
     * @brief 在自动化 UI 测试中删除独立站点分组。
     */
    bool deleteSiteGroupForTesting(const QString &groupName);

    /**
     * @brief 在自动化 UI 测试中删除单条最近会话记录。
     */
    bool removeRecentSessionForTesting(const std::string &siteId);

    /**
     * @brief 在自动化 UI 测试中清空最近会话记录。
     */
    void clearRecentSessionsForTesting();

    /**
     * @brief 在自动化 UI 测试中重命名站点分组。
     * @param oldGroup 原分组名称；为空时表示未分组站点。
     * @param newGroup 新分组名称；为空时表示移动到未分组。
     * @return 至少更新了一个站点时返回 true。
     */
    bool renameSiteGroupForTesting(const QString &oldGroup, const QString &newGroup);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    struct RemoteConnectionResult;
#ifdef _WIN32
    struct RemoteShellDrag;
#endif

    struct RemoteSession
    {
        QString id;
        SiteProfile profile;
        std::shared_ptr<RemoteFileSystem> fileSystem;
        FilePanel *panel = nullptr;
        QString currentPath;
        QStringList knownDirectories;
        bool connected = false;
        bool connecting = false;
        std::uint64_t directoryLoadGeneration = 0;
        int activeRemoteOperationCount = 0;
        int activeRemoteDirectoryLoadCount = 0;
#ifdef _WIN32
        std::shared_ptr<RemoteShellDrag> remoteShellDrag;
#endif
        bool fileTreeVisible = true;
        std::shared_ptr<std::atomic_bool> connectionCanceled;
        QString displayName;
    };

    struct TerminalTab
    {
        QWidget *page = nullptr;
        TerminalWidget *terminal = nullptr;
        SiteProfile profile;
        bool active = true;
        bool closeRequested = false;
        bool hostKeyConflictDetected = false;
        QString hostKeyFingerprint;
    };

    void loadSites();
    /**
     * @brief 保存远程站点的文件树显示偏好，写入失败时显示错误。
     * @param ids 需要更新显示偏好的站点 ID。
     * @param visible 是否显示文件树。
     */
    void saveSiteFileTreeVisibility(const std::vector<std::string> &ids, bool visible);
    void loadSettings();
    void saveSettings();
    void setupMenuBar();
    /** @brief 为样式预览填入模拟站点、传输任务和日志，所有文件使用预览目录。 */
    void setupUiPreview();
    void setupToolBar();
    void setupQuickConnectBar();
    void setupCentralWorkspace(const DependencyCheckResult &dependencyCheck);
    /**
     * @brief 将会话管理控件放入停靠栏，并接收连接、终端和历史记录操作。
     */
    void setupSessionManager();
    /**
     * @brief 把当前会话状态和最近会话记录同步到会话管理器。
     */
    void populateSessionManager();
    /**
     * @brief 为远程会话标签页安装统一风格的关闭按钮。
     * @param index 需要安装自定义关闭按钮的远程标签页索引。
     */
    void installRemoteTabCloseButton(int index);
    void closeRemoteTab(int index);
    void showRemoteTabContextMenu(const QPoint &position);
    void setupSshTerminalManager();
    void openSshTerminal(const SiteProfile &profile);
    void showTerminalTabContextMenu(const QPoint &position);
    void reconnectSshTerminal(const QString &terminalId);
    void handleSshHostKeyConflict(const QString &terminalId);
    void closeTerminalTab(int index);
    void removeTerminalTab(const QString &terminalId);
    void setTerminalWorkspaceMaximized(bool maximized);
    void updateTerminalWorkspaceControls();
    void appendLog(const QString &level, const QString &message);
    void beginBackgroundTask();
    void finishBackgroundTask();
    void cancelActiveTransfersForClose();

    /**
     * @brief 根据自动化测试的对话框设置显示或记录警告消息。
     * @param title 消息框标题或日志前缀。
     * @param message 面向用户的警告文本。
     */
    void showWarningMessage(const QString &title, const QString &message);

    /**
     * @brief 根据自动化测试的对话框设置显示或记录严重错误消息。
     * @param title 消息框标题或日志前缀。
     * @param message 面向用户的严重错误文本。
     */
    void showCriticalMessage(const QString &title, const QString &message);
    SiteProfile profileFromQuickConnect() const;
    void connectQuickProfile();
    void showRemoteProfile(const SiteProfile &profile, const QString &initialRemotePath = {});
    RemoteSession *createRemoteSession(const SiteProfile &profile, std::unique_ptr<RemoteFileSystem> fileSystem);
    RemoteSession *currentRemoteSession() const;
    RemoteSession *remoteSessionByPanel(FilePanel *panel) const;
    RemoteSession *remoteSessionById(const std::string &sessionId) const;
    /**
     * @brief 检查是否有远程会话正在执行初始连接任务。
     * @return 当前存在连接尝试时返回 true。
     */
    bool hasConnectingRemoteSession() const;
    /**
     * @brief 在后台线程启动初始远程连接和默认目录加载。
     * @param session 持有待连接状态的会话对象。
     */
    void startRemoteConnection(RemoteSession &session);
    /**
     * @brief 将后台连接结果回填到 UI 线程。
     * @param sessionId 任务启动时捕获的会话 id。
     * @param result 后台任务返回的连接结果和后端所有权。
     */
    void finishRemoteConnection(const QString &sessionId, const std::shared_ptr<RemoteConnectionResult> &result);
    /**
     * @brief 请求逻辑取消正在进行中的远程连接。
     * @param session 需要取消连接尝试的会话。
     */
    void cancelRemoteConnection(RemoteSession &session);
    void reconnectRemoteSession(RemoteSession &session);
    /**
     * @brief 按未连接、连接中和已连接状态更新菜单与快速连接控件。
     */
    void updateRemoteConnectionActions();
    bool loadRemotePath(RemoteSession &session, const QString &path, bool addToHistory, QString *errorMessage = nullptr);
    bool loadRemotePath(const QString &path, bool addToHistory, QString *errorMessage = nullptr);
    void refreshRemote();
    void disconnectRemote();
    void createRemoteDirectory(RemoteSession &session, const QString &path);
    /**
     * @brief 在已连接的远程文件系统上创建空文件。
     * @param path 要创建的远程文件绝对路径。
     */
    void createRemoteFile(RemoteSession &session, const QString &path);
    void startRemoteMutation(RemoteSession &session,
                             const QString &errorTitle,
                             const QString &successMessage,
                             std::function<RemoteOperationResult(RemoteFileSystem &)> operation,
                             std::function<void(RemoteSession &)> successHandler = {});
    void removeRemotePath(RemoteSession &session, const QString &path, std::optional<FileItemType> knownType = std::nullopt);
    void removeRemotePath(const QString &path);
    void finishRemoteRemove(const QString &sessionId, const QString &path, const QString &errorMessage);
    void renameRemotePath(RemoteSession &session, const QString &sourcePath, const QString &targetPath);
    void setRemotePermissions(RemoteSession &session, const QString &path, int mode, bool recursive);
    void moveRemotePaths(RemoteSession &session, const QList<RemoteTransferItem> &sourceItems, const QString &targetDirectory);
    void setRemoteConnectionState(RemoteSession &session, bool connected, const QString &message);
    void updateFileSplitterLayout();
    /**
     * @brief 同步本地和远程面板的文件树状态，并保存全局和站点偏好。
     * @param visible 是否显示文件树。
     */
    void setAllFileTreesVisible(bool visible);
    void setLocalFileTreeVisible(bool visible);
    /**
     * @brief 仅应用并持久化指定远程会话的文件树显示状态。
     * @param session 待更新的远程会话，可为空。
     * @param visible 是否显示该会话的文件树。
     */
    void setFileTreeVisibilityForSession(RemoteSession *session, bool visible);
    void updateFileTreeActionState();
    /**
     * @brief 将传输任务加入队列并刷新传输表格。
     * @param job 待显示和调度的传输任务。
     */
    void enqueueTransferJob(const TransferJob &job);
    /**
     * @brief 根据子文件任务状态更新目录传输的聚合行。
     */
    void updateDirectoryTransferParents();
    void refreshPreparingTransfer(const QString &parentJobId);
    /**
     * @brief 为目录传输创建可见的父任务行。
     * @param direction 上传或下载方向。
     * @param name 目录显示名称。
     * @param localPath 本地目录根路径。
     * @param remotePath 远程目录根路径。
     * @param session 当前远程会话。
     * @return 生成的父任务传输 id。
     */
    QString enqueueDirectoryTransferParent(TransferDirection direction, const QString &name, const QString &localPath, const QString &remotePath, const RemoteSession &session);
    /**
     * @brief 通过核心传输管理器执行等待中的传输任务。
     */
    void processTransferQueue();
    void handleTransferProgress(const QString &jobId, std::int64_t transferredBytes, std::int64_t totalBytes);
    void handleDirectoryReplacementEntryProgress(
        const QString &parentJobId,
        const QString &relativePath,
        std::int64_t transferredBytes,
        std::int64_t totalBytes,
        int state);
    void scheduleTransferTableRefresh();
    void handleTransferFinished(const QString &jobId, const RemoteOperationResult &result, bool canceled);
    bool hasRunningTransferForSession(const QString &sessionId, bool includeDirectoryLoads = true) const;
    void refreshTransferTable();
    void updateTransferActionButtons();
    QString selectedTransferJobId() const;
    void cancelSelectedTransferJob();
    void retrySelectedTransferJob();
    void clearFinishedTransferJobs();
    void showAboutDialog();
    void uploadLocalFile(const QString &localPath);
    void uploadLocalPath(RemoteSession &session, const QString &localPath, const QString &targetDirectory = {});
    void uploadLocalPaths(RemoteSession &session, const QStringList &localPaths, const QString &targetDirectory = {});
    struct RemoteDropBatch
    {
        QString sessionId;
        std::shared_ptr<RemoteFileSystem> fileSystem;
        QString targetDirectory;
        QStringList sourcePaths;
        bool move = false;
    };
    void enqueueRemoteDropBatch(RemoteDropBatch batch);
    void processNextRemoteDropBatch();
    void execTransferConflictDialog(TransferConflictDialog &dialog);
    void finishRemoteDropBatch(
        const RemoteDropBatch &batch,
        const std::map<QString, FileItem> &targets,
        const std::map<QString, FileItem> &sources,
        const QString &error);
    void queuePreparedUpload(RemoteSession &session, const QFileInfo &source, const QString &targetPath, bool replace);
    void startLocalDirectoryUploadPreparation(RemoteSession &session, const QString &localDirectoryPath, const QString &remoteDirectoryPath, const QString &parentJobId);
    bool remotePathExists(RemoteSession &session, const QString &remotePath, FileItem *item = nullptr);
    void downloadRemoteFile(RemoteSession &session, const QString &remotePath, const QString &targetDirectory = {});
    void downloadRemoteFile(const QString &remotePath);
    void downloadRemotePath(RemoteSession &session, const QString &remotePath, const QString &targetDirectory = {});
    void startRemoteDirectoryDownloadPreparation(RemoteSession &session, const QString &remoteDirectoryPath, const QString &localDirectoryPath, const QString &parentJobId);
    void appendPreparedDirectoryTransferJobs(const QString &parentJobId, const std::vector<TransferJob> &jobs);
    void finishPreparedDirectoryTransfer(const QString &parentJobId, const QString &errorMessage);
    void handlePreparedDirectoryTransfer(const QString &parentJobId, const std::vector<TransferJob> &jobs, const QString &errorMessage);
    bool enqueueRemoteDirectoryDownload(RemoteSession &session, const QString &remoteDirectoryPath, const QString &localDirectoryPath, const QString &parentJobId = {}, QString *errorMessage = nullptr);
    int siteIndexById(const std::string &siteId) const;
    void connectSiteAtIndex(int index, const QString &initialRemotePath = {});
    void removeRecentSession(const std::string &siteId);
    void clearRecentSessions();
    void recordRecentSession(const RemoteSession &session);
    void connectRecentSession(const std::string &siteId, const QString &lastRemotePath);
    /**
     * @brief 使用用户激活的站点配置填充快速连接栏。
     * @param profile 要展示的站点配置。
     */
    void fillQuickConnectFromSite(const SiteProfile &profile);

private:
    const QString m_previewDirectory;
    QString m_styleSheetResource;
    SiteCatalog m_siteCatalog;
    SettingsStore m_settingsStore;
    UserSettings m_settings;
    std::unique_ptr<RemoteFileSystem> m_testingRemoteFileSystem;
    std::unique_ptr<ExternalEditManager> m_externalEditManager;
    std::unique_ptr<dirbridge::terminal::SshTerminalManager> m_sshTerminalManager;
    bool m_dialogsSuppressedForTesting = false;
    std::vector<std::unique_ptr<RemoteSession>> m_remoteSessions;
    TransferQueue m_transferQueue;
    std::deque<RemoteDropBatch> m_remoteDropBatches;
    std::function<void()> m_preparedRemoteDrop;
    bool m_remoteDropBatchActive = false;
    bool m_transferConflictDialogActive = false;
    int m_activeBackgroundTaskCount = 0;
    bool m_closePending = false;
    bool m_closeReady = false;
    bool m_transferWorkerRunning = false;
    bool m_transferTableRefreshScheduled = false;
    QString m_runningTransferJobId;
    QThread *m_transferThread = nullptr;
    std::map<std::string, std::shared_ptr<std::atomic_bool>> m_transferCancelFlags;
    std::set<QString> m_pendingRemoteDeletes;
    std::map<QString, TerminalTab> m_terminalUiSessions;

    QAction *m_disconnectAction = nullptr;
    QAction *m_refreshAction = nullptr;
    QAction *m_fileTreeAction = nullptr;
    QComboBox *m_protocolCombo = nullptr;
    QLineEdit *m_hostEdit = nullptr;
    QLineEdit *m_portEdit = nullptr;
    QLineEdit *m_userEdit = nullptr;
    QLineEdit *m_passwordEdit = nullptr;
    QLineEdit *m_remotePathEdit = nullptr;
    QPushButton *m_connectButton = nullptr;
    QPushButton *m_saveSiteButton = nullptr;
    SessionManagerWidget *m_sessionManager = nullptr;
    QDockWidget *m_sessionDock = nullptr;
    QTreeWidget *m_transferTable = nullptr;
    QPushButton *m_cancelTransferButton = nullptr;
    QPushButton *m_retryTransferButton = nullptr;
    QPushButton *m_clearFinishedTransfersButton = nullptr;
    QTreeWidget *m_logView = nullptr;
    QTabWidget *m_bottomTabs = nullptr;
    QTabWidget *m_terminalTabs = nullptr;
    QWidget *m_terminalHost = nullptr;
    QToolButton *m_terminalMaximizeButton = nullptr;
    FilePanel *m_localPanel = nullptr;
    QSplitter *m_workspaceSplitter = nullptr;
    QSplitter *m_fileSplitter = nullptr;
    QTabWidget *m_remoteTabs = nullptr;
    FilePanel *m_remotePanel = nullptr;
    QList<int> m_workspaceSplitterSizes;
    bool m_terminalWorkspaceMaximized = false;
};

#endif // DIRBRIDGE_UI_MAINWINDOW_H

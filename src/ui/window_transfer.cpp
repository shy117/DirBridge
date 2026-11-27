#include "ui/MainWindow.h"

#include "core/FileReplacement.h"
#include "core/TransferManager.h"
#include "ui/FilePanel.h"
#include "ui/TransferConflictDialog.h"
#include "ui/panel_shared.h"
#include "ui/window_shared.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QThread>
#include <QTimer>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QTreeWidgetItemIterator>

using namespace window_shared;

namespace
{
QString suggestConflictName(
    const QString &originalName,
    bool isDirectory,
    const std::function<bool(const QString &)> &targetNameExists)
{
    const QString suffix = isDirectory ? QString() : QFileInfo(originalName).completeSuffix();
    const qsizetype suffixLength = suffix.isEmpty() ? 0 : suffix.size() + 1;
    const bool hasExtension = suffixLength > 0 && suffixLength < originalName.size();
    const QString baseName = hasExtension ? originalName.left(originalName.size() - suffixLength) : originalName;
    const QString extension = hasExtension ? originalName.right(suffixLength) : QString();
    for (int index = 1; index < 10000; ++index)
    {
        const QString candidate = baseName + QString(" (%1)").arg(index) + extension;
        if (!targetNameExists(candidate))
        {
            return candidate;
        }
    }
    // Let the dialog show the occupied name and accept a manual name.
    return baseName + " (1)" + extension;
}

RemoteOperationResult checkUnusedRemoteTarget(RemoteFileSystem &fileSystem, const QString &path)
{
    const int slash = path.lastIndexOf('/');
    const QString directory = slash > 0 ? path.left(slash) : QString("/");
    const std::string name = remoteBaseName(path).toStdString();
    try
    {
        for (const FileItem &item : fileSystem.listDirectory(directory.toStdString()))
        {
            if (item.name == name)
            {
                return {false, QString("目标名称已被占用：%1").arg(path).toStdString()};
            }
        }
        return {true, {}};
    }
    catch (const std::exception &error)
    {
        return {false, error.what()};
    }
}

TransferConflictDialog::ItemDetails localConflictDetails(const QFileInfo &info)
{
    TransferConflictDialog::ItemDetails details;
    details.name = info.fileName();
    details.path = info.absoluteFilePath();
    details.kind = info.isDir()
        ? TransferConflictDialog::ItemKind::Directory
        : TransferConflictDialog::ItemKind::File;
    details.size = info.isFile() ? info.size() : -1;
    details.modifiedTime = info.lastModified();
    return details;
}

TransferConflictDialog::ItemDetails remoteConflictDetails(const FileItem &item, const QString &fallbackPath)
{
    TransferConflictDialog::ItemDetails details;
    details.name = item.name.empty() ? remoteBaseName(fallbackPath) : QString::fromStdString(item.name);
    details.path = item.path.empty() ? fallbackPath : QString::fromStdString(item.path);
    details.kind = item.type == FileItemType::Directory
        ? TransferConflictDialog::ItemKind::Directory
        : TransferConflictDialog::ItemKind::File;
    details.size = item.type == FileItemType::File ? item.size : -1;
    details.modifiedTime = panel_shared::parseRemoteModifiedTime(QString::fromStdString(item.modifiedTime));
    return details;
}

bool isSameLocalDirectory(const QString &left, const QString &right)
{
    const QString normalizedLeft = QDir::cleanPath(QFileInfo(left).absoluteFilePath());
    const QString normalizedRight = QDir::cleanPath(QFileInfo(right).absoluteFilePath());
#ifdef _WIN32
    return normalizedLeft.compare(normalizedRight, Qt::CaseInsensitive) == 0;
#else
    return normalizedLeft == normalizedRight;
#endif
}

}

/**
 * @brief 将传输任务加入队列，并刷新传输表格。
 * @param job 待加入队列的传输任务。
 */
void MainWindow::enqueueTransferJob(const TransferJob &job)
{
    if (m_closePending)
    {
        return;
    }

    m_transferQueue.enqueue(job);
    refreshTransferTable();
}

/**
 * @brief 创建目录传输的父任务行，用于汇总子文件任务进度。
 * @param direction 传输方向。
 * @param name 目录显示名。
 * @param localPath 本地目录根路径。
 * @param remotePath 远程目录根路径。
 * @param session 当前远程会话。
 * @return 生成的父任务 id。
 */
QString MainWindow::enqueueDirectoryTransferParent(TransferDirection direction, const QString &name, const QString &localPath, const QString &remotePath, const RemoteSession &session)
{
    TransferJob parent;
    parent.id = makeTransferJobId(direction == TransferDirection::Upload ? "upload-dir" : "download-dir");
    parent.name = name.toStdString();
    parent.kind = TransferJobKind::Directory;
    parent.direction = direction;
    parent.status = TransferStatus::Preparing;
    parent.localPath = localPath.toStdString();
    parent.remotePath = remotePath.toStdString();
    parent.sessionId = session.id.toStdString();
    parent.sessionName = session.displayName.toStdString();
    parent.totalBytes = 0;
    parent.transferredBytes = 0;
    parent.startedAtMs = currentEpochMillis();
    parent.preparationFinished = false;
    enqueueTransferJob(parent);
    QTimer::singleShot(1000, this, [this, parentJobId = QString::fromStdString(parent.id)]() {
        refreshPreparingTransfer(parentJobId);
    });
    return QString::fromStdString(parent.id);
}

void MainWindow::refreshPreparingTransfer(const QString &parentJobId)
{
    const TransferJob *parent = m_transferQueue.find(parentJobId.toStdString());
    if (parent == nullptr || parent->preparationFinished
        || parent->status == TransferStatus::Canceled || parent->status == TransferStatus::Canceling)
    {
        return;
    }
    refreshTransferTable();
    QTimer::singleShot(1000, this, [this, parentJobId]() {
        refreshPreparingTransfer(parentJobId);
    });
}

/**
 * @brief 根据目录传输子任务状态刷新父任务聚合进度。
 */
void MainWindow::updateDirectoryTransferParents()
{
    for (const TransferJob &snapshot : m_transferQueue.jobs())
    {
        if (snapshot.kind != TransferJobKind::Directory)
        {
            continue;
        }

        TransferJob *parent = m_transferQueue.find(snapshot.id);
        if (parent == nullptr)
        {
            continue;
        }

        int totalChildren = 0;
        int finishedChildren = 0;
        std::int64_t totalBytes = 0;
        std::int64_t transferredBytes = 0;
        std::int64_t startedAtMs = 0;
        std::int64_t finishedAtMs = 0;
        double currentBytesPerSecond = 0.0;
        bool hasFailed = false;
        bool hasCanceled = false;
        bool hasRunning = false;
        bool hasPending = false;
        QStringList messages;

        for (const TransferJob &child : m_transferQueue.jobs())
        {
            if (child.parentId != parent->id)
            {
                continue;
            }

            ++totalChildren;
            if (child.totalBytes > 0)
            {
                totalBytes += child.totalBytes;
                transferredBytes += std::max<std::int64_t>(0, std::min(child.transferredBytes, child.totalBytes));
            }
            if (child.status == TransferStatus::Completed || child.status == TransferStatus::Failed || child.status == TransferStatus::Canceled)
            {
                ++finishedChildren;
            }
            if (child.startedAtMs > 0 && (startedAtMs == 0 || child.startedAtMs < startedAtMs))
            {
                startedAtMs = child.startedAtMs;
            }
            if (child.finishedAtMs > finishedAtMs)
            {
                finishedAtMs = child.finishedAtMs;
            }
            if (child.status == TransferStatus::Running)
            {
                currentBytesPerSecond += child.currentBytesPerSecond;
            }
            hasFailed = hasFailed || child.status == TransferStatus::Failed;
            hasCanceled = hasCanceled || child.status == TransferStatus::Canceled || child.status == TransferStatus::Canceling;
            hasRunning = hasRunning || child.status == TransferStatus::Running;
            hasPending = hasPending || child.status == TransferStatus::Pending;
            const QString childMessage = transferMessageText(child);
            if (!childMessage.isEmpty() && child.status != TransferStatus::Completed)
            {
                messages << childMessage;
            }
        }

        parent->totalChildren = totalChildren;
        parent->finishedChildren = finishedChildren;
        parent->totalBytes = totalBytes > 0 ? totalBytes : totalChildren;
        parent->transferredBytes = totalBytes > 0 ? transferredBytes : finishedChildren;
        if (parent->status == TransferStatus::Canceled || parent->status == TransferStatus::Canceling)
        {
            parent->currentBytesPerSecond = 0.0;
            parent->finishedAtMs = parent->finishedAtMs > 0 ? parent->finishedAtMs : currentEpochMillis();
            continue;
        }
        if (parent->preparationFailed)
        {
            parent->status = TransferStatus::Failed;
            parent->currentBytesPerSecond = 0.0;
            parent->finishedAtMs = parent->finishedAtMs > 0 ? parent->finishedAtMs : currentEpochMillis();
            continue;
        }
        if (startedAtMs > 0 && parent->startedAtMs <= 0)
        {
            parent->startedAtMs = startedAtMs;
        }
        parent->currentBytesPerSecond = currentBytesPerSecond;
        if (!parent->preparationFinished)
        {
            parent->status = TransferStatus::Preparing;
            parent->errorMessage = QString("已发现 %1 个文件，正在准备目录").arg(totalChildren).toStdString();
            continue;
        }
        if (totalChildren == 0 && parent->status == TransferStatus::Preparing)
        {
            parent->totalBytes = 0;
            parent->transferredBytes = 0;
        }
        else if (totalChildren == 0)
        {
            parent->status = TransferStatus::Completed;
        }
        else if (hasFailed)
        {
            parent->status = TransferStatus::Failed;
        }
        else if (hasCanceled)
        {
            parent->status = TransferStatus::Canceled;
        }
        else if (finishedChildren == totalChildren)
        {
            parent->status = TransferStatus::Completed;
        }
        else if (hasRunning || finishedChildren > 0)
        {
            parent->status = TransferStatus::Running;
        }
        else if (hasPending)
        {
            parent->status = TransferStatus::Pending;
        }
        if (parent->status == TransferStatus::Completed
            || parent->status == TransferStatus::Failed
            || parent->status == TransferStatus::Canceled)
        {
            parent->finishedAtMs = parent->finishedAtMs > 0 ? parent->finishedAtMs : std::max(finishedAtMs, currentEpochMillis());
            parent->currentBytesPerSecond = 0.0;
        }
        parent->errorMessage = messages.isEmpty()
            ? QString("%1 / %2 个文件").arg(finishedChildren).arg(totalChildren).toStdString()
            : messages.join("; ").toStdString();
    }
}

/**
 * @brief 调度下一个待执行传输任务，并在后台线程中执行。
 */
void MainWindow::processTransferQueue()
{
    if (m_closePending)
    {
        refreshTransferTable();
        return;
    }

    if (m_transferWorkerRunning)
    {
        return;
    }

    TransferJob *job = m_transferQueue.nextPending();
    if (job == nullptr)
    {
        refreshTransferTable();
        return;
    }

    RemoteSession *session = remoteSessionById(job->sessionId);
    if (session == nullptr || !session->connected || session->fileSystem == nullptr)
    {
        job->status = TransferStatus::Failed;
        job->errorMessage = "remote session is not available";
        refreshTransferTable();
        processTransferQueue();
        return;
    }

    job->status = TransferStatus::Running;
    job->errorMessage.clear();
    const std::int64_t transferStartedAtMs = currentEpochMillis();
    if (job->startedAtMs <= 0)
    {
        job->startedAtMs = transferStartedAtMs;
    }
    job->finishedAtMs = 0;
    job->lastProgressAtMs = transferStartedAtMs;
    job->lastProgressBytes = std::max<std::int64_t>(0, job->transferredBytes);
    job->currentBytesPerSecond = 0.0;
    const TransferJob jobSnapshot = *job;
    auto cancelFlag = std::make_shared<std::atomic_bool>(false);
    m_transferCancelFlags[jobSnapshot.id] = cancelFlag;
    m_runningTransferJobId = QString::fromStdString(jobSnapshot.id);
    m_transferWorkerRunning = true;
    refreshTransferTable();

    const std::shared_ptr<RemoteFileSystem> fileSystem = session->fileSystem;
    QPointer<MainWindow> window(this);
    QThread *thread = QThread::create([window, fileSystem, jobSnapshot, cancelFlag]() {
        auto lastProgressAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(250);
        const QString jobId = QString::fromStdString(jobSnapshot.id);
        auto progress = [window, jobId, cancelFlag, &lastProgressAt](std::int64_t transferredBytes, std::int64_t totalBytes) {
            if (cancelFlag->load())
            {
                return false;
            }

            const auto now = std::chrono::steady_clock::now();
            const bool terminalProgress = totalBytes > 0 && transferredBytes >= totalBytes;
            if (terminalProgress || now - lastProgressAt >= std::chrono::milliseconds(100))
            {
                lastProgressAt = now;
                if (window != nullptr)
                {
                    QMetaObject::invokeMethod(window.data(), [window, jobId, transferredBytes, totalBytes]() {
                        if (window != nullptr)
                        {
                            window->handleTransferProgress(jobId, transferredBytes, totalBytes);
                        }
                    }, Qt::QueuedConnection);
                }
            }
            return !cancelFlag->load();
        };
        auto entryProgress = [window, parentJobId = QString::fromStdString(jobSnapshot.id)](
                                 const std::string &relativePath,
                                 std::int64_t transferredBytes,
                                 std::int64_t totalBytes,
                                 file_replacement::DirectoryEntryTransferState state) {
            if (window == nullptr)
            {
                return;
            }
            QMetaObject::invokeMethod(window.data(), [
                window,
                parentJobId,
                relativePath = QString::fromStdString(relativePath),
                transferredBytes,
                totalBytes,
                state]() {
                if (window != nullptr)
                {
                    window->handleDirectoryReplacementEntryProgress(
                        parentJobId,
                        relativePath,
                        transferredBytes,
                        totalBytes,
                        static_cast<int>(state));
                }
            }, Qt::QueuedConnection);
        };

        RemoteOperationResult result;
        if (fileSystem == nullptr)
        {
            result = {false, "remote session is not available"};
        }
        else if (jobSnapshot.direction == TransferDirection::Upload)
        {
            if (jobSnapshot.kind == TransferJobKind::DirectoryReplacement)
            {
                result = jobSnapshot.replaceExisting
                    ? file_replacement::uploadDirectoryReplacing(
                          *fileSystem,
                          jobSnapshot.localPath,
                          jobSnapshot.remotePath,
                          progress,
                          entryProgress)
                    : RemoteOperationResult{false, "directory replacement job is missing the replacement flag"};
            }
            else
            {
                if (jobSnapshot.replaceExisting)
                {
                    result = file_replacement::uploadFileReplacing(*fileSystem, jobSnapshot.localPath, jobSnapshot.remotePath, progress);
                }
                else if (jobSnapshot.parentId.empty())
                {
                    result = checkUnusedRemoteTarget(*fileSystem, QString::fromStdString(jobSnapshot.remotePath));
                    if (result.success)
                    {
                        result = fileSystem->uploadFile(jobSnapshot.localPath, jobSnapshot.remotePath, progress);
                    }
                }
                else
                {
                    result = fileSystem->uploadFile(jobSnapshot.localPath, jobSnapshot.remotePath, progress);
                }
            }
        }
        else
        {
            if (jobSnapshot.kind == TransferJobKind::DirectoryReplacement)
            {
                result = jobSnapshot.replaceExisting
                    ? file_replacement::downloadDirectoryReplacing(
                          *fileSystem,
                          jobSnapshot.remotePath,
                          jobSnapshot.localPath,
                          progress,
                          entryProgress)
                    : RemoteOperationResult{false, "directory replacement job is missing the replacement flag"};
            }
            else
            {
                result = jobSnapshot.replaceExisting
                    ? file_replacement::downloadFileReplacing(*fileSystem, jobSnapshot.remotePath, jobSnapshot.localPath, progress)
                    : fileSystem->downloadFile(jobSnapshot.remotePath, jobSnapshot.localPath, progress);
            }
        }

        const bool canceled = cancelFlag->load();
        if (window != nullptr)
        {
            QMetaObject::invokeMethod(window.data(), [window, jobId, result, canceled]() {
                if (window != nullptr)
                {
                    window->handleTransferFinished(jobId, result, canceled);
                }
            }, Qt::QueuedConnection);
        }
    });
    m_transferThread = thread;
    beginBackgroundTask();
    connect(thread, &QThread::finished, this, [this]() {
        finishBackgroundTask();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

/**
 * @brief 接收后台传输进度并刷新对应任务行。
 * @param jobId 传输任务 id。
 * @param transferredBytes 已传输字节数。
 * @param totalBytes 总字节数。
 */
void MainWindow::handleTransferProgress(const QString &jobId, std::int64_t transferredBytes, std::int64_t totalBytes)
{
    TransferJob *job = m_transferQueue.find(jobId.toStdString());
    if (job == nullptr
        || job->status == TransferStatus::Completed
        || job->status == TransferStatus::Failed
        || job->status == TransferStatus::Canceled)
    {
        return;
    }

    if (totalBytes > 0)
    {
        job->totalBytes = totalBytes;
    }
    const std::int64_t now = currentEpochMillis();
    const std::int64_t previousAt = job->lastProgressAtMs;
    const std::int64_t previousBytes = job->lastProgressBytes;
    job->transferredBytes = std::max<std::int64_t>(0, transferredBytes);
    if (previousAt > 0 && now > previousAt && job->transferredBytes >= previousBytes)
    {
        const double seconds = static_cast<double>(now - previousAt) / 1000.0;
        if (seconds > 0.0)
        {
            job->currentBytesPerSecond = static_cast<double>(job->transferredBytes - previousBytes) / seconds;
        }
    }
    job->lastProgressAtMs = now;
    job->lastProgressBytes = job->transferredBytes;
    scheduleTransferTableRefresh();
}

void MainWindow::handleDirectoryReplacementEntryProgress(
    const QString &parentJobId,
    const QString &relativePath,
    std::int64_t transferredBytes,
    std::int64_t totalBytes,
    int state)
{
    TransferJob *parent = m_transferQueue.find(parentJobId.toStdString());
    if (parent == nullptr || parent->kind != TransferJobKind::DirectoryReplacement)
    {
        return;
    }

    const QString normalizedRelativePath = QDir::fromNativeSeparators(relativePath);
    const QString localPath = QDir(QString::fromStdString(parent->localPath)).filePath(normalizedRelativePath);
    const QString remotePath = joinRemotePath(QString::fromStdString(parent->remotePath), normalizedRelativePath);
    TransferJob *entryJob = nullptr;
    for (const TransferJob &snapshot : m_transferQueue.jobs())
    {
        if (snapshot.parentId == parent->id
            && snapshot.localPath == localPath.toStdString()
            && snapshot.remotePath == remotePath.toStdString())
        {
            entryJob = m_transferQueue.find(snapshot.id);
            break;
        }
    }

    if (entryJob == nullptr)
    {
        TransferJob entry;
        entry.id = makeTransferJobId(parent->direction == TransferDirection::Upload
            ? "upload-replacement-entry"
            : "download-replacement-entry");
        entry.name = QFileInfo(normalizedRelativePath).fileName().toStdString();
        entry.kind = TransferJobKind::DirectoryEntry;
        entry.parentId = parent->id;
        entry.direction = parent->direction;
        entry.status = TransferStatus::Pending;
        entry.localPath = localPath.toStdString();
        entry.remotePath = remotePath.toStdString();
        entry.sessionId = parent->sessionId;
        entry.sessionName = parent->sessionName;
        entry.totalBytes = totalBytes;
        entry.transferredBytes = 0;
        const TransferJob &queuedEntry = m_transferQueue.enqueue(std::move(entry));
        entryJob = m_transferQueue.find(queuedEntry.id);
    }
    if (entryJob == nullptr)
    {
        return;
    }

    const auto entryState = static_cast<file_replacement::DirectoryEntryTransferState>(state);
    const std::int64_t now = currentEpochMillis();
    const std::int64_t previousAt = entryJob->lastProgressAtMs;
    const std::int64_t previousBytes = entryJob->lastProgressBytes;
    entryJob->transferredBytes = std::max<std::int64_t>(0, transferredBytes);
    if (totalBytes >= 0)
    {
        entryJob->totalBytes = totalBytes;
    }

    switch (entryState)
    {
    case file_replacement::DirectoryEntryTransferState::Pending:
        entryJob->status = TransferStatus::Pending;
        break;
    case file_replacement::DirectoryEntryTransferState::Running:
        entryJob->status = TransferStatus::Running;
        entryJob->startedAtMs = entryJob->startedAtMs > 0 ? entryJob->startedAtMs : now;
        break;
    case file_replacement::DirectoryEntryTransferState::Completed:
        entryJob->status = TransferStatus::Completed;
        entryJob->startedAtMs = entryJob->startedAtMs > 0 ? entryJob->startedAtMs : now;
        entryJob->finishedAtMs = now;
        if (entryJob->totalBytes < 0)
        {
            entryJob->totalBytes = entryJob->transferredBytes;
        }
        entryJob->currentBytesPerSecond = 0.0;
        break;
    case file_replacement::DirectoryEntryTransferState::Failed:
        entryJob->status = TransferStatus::Failed;
        entryJob->finishedAtMs = now;
        entryJob->currentBytesPerSecond = 0.0;
        break;
    }

    if (entryJob->status == TransferStatus::Running
        && previousAt > 0 && now > previousAt && entryJob->transferredBytes >= previousBytes)
    {
        const double seconds = static_cast<double>(now - previousAt) / 1000.0;
        entryJob->currentBytesPerSecond = seconds > 0.0
            ? static_cast<double>(entryJob->transferredBytes - previousBytes) / seconds
            : 0.0;
    }
    entryJob->lastProgressAtMs = now;
    entryJob->lastProgressBytes = entryJob->transferredBytes;
    scheduleTransferTableRefresh();
}

void MainWindow::scheduleTransferTableRefresh()
{
    if (m_transferTableRefreshScheduled)
    {
        return;
    }
    m_transferTableRefreshScheduled = true;
    QTimer::singleShot(100, this, [this]() {
        m_transferTableRefreshScheduled = false;
        refreshTransferTable();
    });
}

/**
 * @brief 处理后台传输完成、失败或取消后的队列状态。
 * @param jobId 传输任务 id。
 * @param result 远程后端返回的执行结果。
 * @param canceled 是否由用户取消触发。
 */
void MainWindow::handleTransferFinished(const QString &jobId, const RemoteOperationResult &result, bool canceled)
{
    TransferJob *job = m_transferQueue.find(jobId.toStdString());
    bool refreshRemoteDirectory = false;
    if (job != nullptr)
    {
        const bool wasCanceling = job->status == TransferStatus::Canceling;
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
        job->finishedAtMs = currentEpochMillis();
        job->currentBytesPerSecond = 0.0;

        if (job->kind == TransferJobKind::DirectoryReplacement)
        {
            for (const TransferJob &snapshot : m_transferQueue.jobs())
            {
                if (snapshot.parentId != job->id
                    || snapshot.status == TransferStatus::Completed
                    || snapshot.status == TransferStatus::Failed
                    || snapshot.status == TransferStatus::Canceled)
                {
                    continue;
                }
                TransferJob *entry = m_transferQueue.find(snapshot.id);
                if (entry != nullptr)
                {
                    entry->status = job->status == TransferStatus::Canceled
                        ? TransferStatus::Canceled
                        : TransferStatus::Failed;
                    entry->finishedAtMs = job->finishedAtMs;
                    entry->currentBytesPerSecond = 0.0;
                }
            }
        }

        if (job->direction == TransferDirection::Upload)
        {
            if (job->parentId.empty())
            {
                refreshRemoteDirectory = job->status == TransferStatus::Completed;
            }
            else
            {
                const TransferJob *parent = m_transferQueue.find(job->parentId);
                const bool allChildrenFinished = parent != nullptr
                    && parent->preparationFinished
                    && std::all_of(m_transferQueue.jobs().begin(), m_transferQueue.jobs().end(), [parent](const TransferJob &candidate) {
                        return candidate.parentId != parent->id
                            || candidate.status == TransferStatus::Completed
                            || candidate.status == TransferStatus::Failed
                            || candidate.status == TransferStatus::Canceled;
                    });
                refreshRemoteDirectory = allChildrenFinished;
            }
            if (refreshRemoteDirectory)
            {
                RemoteSession *session = remoteSessionById(job->sessionId);
                if (session != nullptr && session->connected)
                {
                    loadRemotePath(*session, session->currentPath, false);
                }
            }
        }
        else if (m_localPanel != nullptr)
        {
            bool refreshLocalDirectory = job->parentId.empty()
                && job->status == TransferStatus::Completed;
            const TransferJob *completedRoot = job;
            if (!job->parentId.empty())
            {
                const TransferJob *parent = m_transferQueue.find(job->parentId);
                completedRoot = parent;
                refreshLocalDirectory = parent != nullptr
                    && parent->preparationFinished
                    && std::all_of(m_transferQueue.jobs().begin(), m_transferQueue.jobs().end(), [parent](const TransferJob &candidate) {
                        return candidate.parentId != parent->id
                            || candidate.status == TransferStatus::Completed
                            || candidate.status == TransferStatus::Failed
                            || candidate.status == TransferStatus::Canceled;
                    });
            }
            const QString completedTargetDirectory = completedRoot == nullptr
                ? QString()
                : QFileInfo(QString::fromStdString(completedRoot->localPath)).absolutePath();
            if (refreshLocalDirectory
                && isSameLocalDirectory(completedTargetDirectory, m_localPanel->currentPath()))
            {
                m_localPanel->refresh();
            }
        }
    }

    m_transferCancelFlags.erase(jobId.toStdString());
    m_transferWorkerRunning = false;
    m_runningTransferJobId.clear();
    m_transferThread = nullptr;
    refreshTransferTable();
    processTransferQueue();
}

/**
 * @brief 判断指定会话是否仍有目录加载、删除或传输任务在运行。
 * @param sessionId 远程会话 id。
 * @param includeDirectoryLoads 是否将只读目录加载算作进行中的操作。
 * @return 存在未完成任务时返回 true。
 */
bool MainWindow::hasRunningTransferForSession(const QString &sessionId, bool includeDirectoryLoads) const
{
    const RemoteSession *session = remoteSessionById(sessionId.toStdString());
    if (session != nullptr
        && (session->activeRemoteOperationCount > 0
            || (includeDirectoryLoads && session->activeRemoteDirectoryLoadCount > 0)))
    {
        return true;
    }

    const QString deletePrefix = sessionId + "\n";
    for (const QString &deleteKey : m_pendingRemoteDeletes)
    {
        if (deleteKey.startsWith(deletePrefix))
        {
            return true;
        }
    }

    for (const TransferJob &job : m_transferQueue.jobs())
    {
        if (QString::fromStdString(job.sessionId) == sessionId
            && (job.status == TransferStatus::Preparing
                || job.status == TransferStatus::Running
                || job.status == TransferStatus::Canceling))
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief 重建传输表格显示，并保留目录任务展开状态。
 */
void MainWindow::refreshTransferTable()
{
    if (m_transferTable == nullptr)
    {
        return;
    }

    updateDirectoryTransferParents();
    const QString selectedId = selectedTransferJobId();
    QScrollBar *scrollBar = m_transferTable->verticalScrollBar();
    const int previousScrollValue = scrollBar == nullptr ? 0 : scrollBar->value();
    const bool followLatest = scrollBar == nullptr
        || m_transferTable->topLevelItemCount() == 0
        || scrollBar->value() >= scrollBar->maximum() - 2;

    const auto updateExistingItem = [this](QTreeWidgetItem *item, const TransferJob &job) {
        if (item == nullptr)
        {
            return;
        }
        item->setText(0, QString::fromStdString(job.name));
        item->setText(1, transferStatusText(job.status));
        item->setText(2, QString("%1%").arg(progressPercent(job)));
        item->setText(3, transferSizeProgressText(job));
        item->setText(4, QString::fromStdString(job.localPath));
        item->setText(5, job.direction == TransferDirection::Upload ? "->" : "<-");
        item->setText(6, QString::fromStdString(job.remotePath));
        item->setText(7, transferSpeedText(job.currentBytesPerSecond));
        item->setText(8, transferRemainingText(job));
        item->setText(9, transferElapsedText(job));
        item->setData(0, Qt::UserRole, QString::fromStdString(job.id));
        auto *bar = qobject_cast<QProgressBar *>(m_transferTable->itemWidget(item, 2));
        if (bar == nullptr)
        {
            bar = new QProgressBar(m_transferTable);
            bar->setRange(0, 100);
            bar->setTextVisible(true);
            bar->setFormat("%p%");
            bar->setMinimumWidth(120);
            bar->setMaximumHeight(18);
            m_transferTable->setItemWidget(item, 2, bar);
        }
        bar->setValue(progressPercent(job));
    };

    std::map<std::string, QTreeWidgetItem *> existingItems;
    QTreeWidgetItemIterator existingIterator(m_transferTable);
    while (*existingIterator != nullptr)
    {
        QTreeWidgetItem *item = *existingIterator;
        existingItems[item->data(0, Qt::UserRole).toString().toStdString()] = item;
        ++existingIterator;
    }
    bool sameStructure = existingItems.size() == m_transferQueue.jobs().size();
    if (sameStructure)
    {
        for (const TransferJob &job : m_transferQueue.jobs())
        {
            const auto existing = existingItems.find(job.id);
            if (existing == existingItems.end())
            {
                sameStructure = false;
                break;
            }
            QTreeWidgetItem *parentItem = existing->second->parent();
            const QString existingParentId = parentItem == nullptr
                ? QString()
                : parentItem->data(0, Qt::UserRole).toString();
            if (existingParentId != QString::fromStdString(job.parentId))
            {
                sameStructure = false;
                break;
            }
        }
    }
    if (sameStructure)
    {
        const QSignalBlocker selectionBlocker(m_transferTable);
        for (const TransferJob &job : m_transferQueue.jobs())
        {
            updateExistingItem(existingItems.at(job.id), job);
        }
        if (followLatest && scrollBar != nullptr)
        {
            m_transferTable->scrollToBottom();
        }
        updateTransferActionButtons();
        return;
    }

    const QSignalBlocker selectionBlocker(m_transferTable);
    std::map<std::string, bool> expandedStates;
    for (int index = 0; index < m_transferTable->topLevelItemCount(); ++index)
    {
        QTreeWidgetItem *item = m_transferTable->topLevelItem(index);
        if (item != nullptr)
        {
            expandedStates[item->data(0, Qt::UserRole).toString().toStdString()] = item->isExpanded();
        }
    }

    auto installProgressBar = [this](QTreeWidgetItem *item, const TransferJob &job) {
        auto *bar = new QProgressBar(m_transferTable);
        bar->setRange(0, 100);
        bar->setValue(progressPercent(job));
        bar->setTextVisible(true);
        bar->setFormat("%p%");
        bar->setMinimumWidth(120);
        bar->setMaximumHeight(18);
        m_transferTable->setItemWidget(item, 2, bar);
    };

    m_transferTable->clear();
    std::map<std::string, QTreeWidgetItem *> parentItems;
    std::map<std::string, QTreeWidgetItem *> allItems;
    for (const TransferJob &job : m_transferQueue.jobs())
    {
        if (!job.parentId.empty())
        {
            continue;
        }

        auto *item = new QTreeWidgetItem({
            QString::fromStdString(job.name),
            transferStatusText(job.status),
            QString("%1%").arg(progressPercent(job)),
            transferSizeProgressText(job),
            QString::fromStdString(job.localPath),
            job.direction == TransferDirection::Upload ? "->" : "<-",
            QString::fromStdString(job.remotePath),
            transferSpeedText(job.currentBytesPerSecond),
            transferRemainingText(job),
            transferElapsedText(job)
        });
        item->setData(0, Qt::UserRole, QString::fromStdString(job.id));
        m_transferTable->addTopLevelItem(item);
        allItems[job.id] = item;
        installProgressBar(item, job);
        if (job.kind == TransferJobKind::Directory
            || job.kind == TransferJobKind::DirectoryReplacement)
        {
            parentItems[job.id] = item;
            const auto expanded = expandedStates.find(job.id);
            item->setExpanded(expanded != expandedStates.end() && expanded->second);
        }
    }

    for (const TransferJob &job : m_transferQueue.jobs())
    {
        if (job.parentId.empty())
        {
            continue;
        }

        const auto parent = parentItems.find(job.parentId);
        if (parent == parentItems.end())
        {
            continue;
        }

        auto *item = new QTreeWidgetItem(parent->second, {
            QString::fromStdString(job.name),
            transferStatusText(job.status),
            QString("%1%").arg(progressPercent(job)),
            transferSizeProgressText(job),
            QString::fromStdString(job.localPath),
            job.direction == TransferDirection::Upload ? "->" : "<-",
            QString::fromStdString(job.remotePath),
            transferSpeedText(job.currentBytesPerSecond),
            transferRemainingText(job),
            transferElapsedText(job)
        });
        item->setData(0, Qt::UserRole, QString::fromStdString(job.id));
        allItems[job.id] = item;
        installProgressBar(item, job);
    }

    const auto selected = allItems.find(selectedId.toStdString());
    if (selected != allItems.end())
    {
        m_transferTable->setCurrentItem(selected->second);
        selected->second->setSelected(true);
    }
    if (followLatest)
    {
        m_transferTable->scrollToBottom();
    }
    else if (scrollBar != nullptr)
    {
        scrollBar->setValue(std::min(previousScrollValue, scrollBar->maximum()));
    }
    updateTransferActionButtons();
}

/**
 * @brief 按当前选择和队列状态刷新取消、重试、清理按钮。
 */
void MainWindow::updateTransferActionButtons()
{
    const QString selectedId = selectedTransferJobId();
    const TransferJob *selectedJob = selectedId.isEmpty() ? nullptr : m_transferQueue.find(selectedId.toStdString());

    const bool canCancel = selectedJob != nullptr
        && selectedJob->kind != TransferJobKind::DirectoryEntry
        && (selectedJob->status == TransferStatus::Preparing
            || selectedJob->status == TransferStatus::Pending
            || selectedJob->status == TransferStatus::Running);
    const bool canRetry = selectedJob != nullptr
        && selectedJob->kind != TransferJobKind::DirectoryEntry
        && !selectedJob->externallyManaged
        && (selectedJob->status == TransferStatus::Failed || selectedJob->status == TransferStatus::Canceled);
    const bool hasFinishedJobs = std::any_of(m_transferQueue.jobs().begin(), m_transferQueue.jobs().end(), [](const TransferJob &job) {
        return job.status == TransferStatus::Completed
            || job.status == TransferStatus::Failed
            || job.status == TransferStatus::Canceled;
    });

    if (m_cancelTransferButton != nullptr)
    {
        m_cancelTransferButton->setEnabled(canCancel);
    }
    if (m_retryTransferButton != nullptr)
    {
        m_retryTransferButton->setEnabled(canRetry);
    }
    if (m_clearFinishedTransfersButton != nullptr)
    {
        m_clearFinishedTransfersButton->setEnabled(hasFinishedJobs);
    }
}

/**
 * @brief 获取传输表格当前选中的任务 id。
 * @return 当前任务 id；未选择时返回空字符串。
 */
QString MainWindow::selectedTransferJobId() const
{
    if (m_transferTable == nullptr || m_transferTable->selectedItems().isEmpty())
    {
        return {};
    }

    QTreeWidgetItem *item = m_transferTable->currentItem();
    if (item == nullptr)
    {
        item = m_transferTable->selectedItems().first();
    }

    return item == nullptr ? QString() : item->data(0, Qt::UserRole).toString();
}

/**
 * @brief 取消当前选中的传输任务，目录任务会连同子任务一起取消。
 */
void MainWindow::cancelSelectedTransferJob()
{
    const QString id = selectedTransferJobId();
    if (id.isEmpty())
    {
        return;
    }

    const TransferJob *selectedJob = m_transferQueue.find(id.toStdString());
    if (selectedJob != nullptr && selectedJob->kind == TransferJobKind::Directory)
    {
        bool changed = m_transferQueue.cancel(selectedJob->id, "用户取消目录传输");
        for (const TransferJob &snapshot : m_transferQueue.jobs())
        {
            if (snapshot.parentId == selectedJob->id)
            {
                changed = m_transferQueue.cancel(snapshot.id, "用户取消目录传输") || changed;
                const auto cancelFlag = m_transferCancelFlags.find(snapshot.id);
                if (cancelFlag != m_transferCancelFlags.end() && cancelFlag->second != nullptr)
                {
                    cancelFlag->second->store(true);
                }
            }
        }
        if (changed)
        {
            appendLog("INFO", QString("目录传输任务已取消：%1").arg(id));
            refreshTransferTable();
        }
        return;
    }

    if (m_transferQueue.cancel(id.toStdString(), "用户取消传输"))
    {
        const auto cancelFlag = m_transferCancelFlags.find(id.toStdString());
        if (cancelFlag != m_transferCancelFlags.end() && cancelFlag->second != nullptr)
        {
            cancelFlag->second->store(true);
        }
        appendLog("INFO", QString("传输任务已取消：%1").arg(id));
        refreshTransferTable();
    }
}

/**
 * @brief 重试当前选中的失败或已取消传输任务。
 */
void MainWindow::retrySelectedTransferJob()
{
    const QString id = selectedTransferJobId();
    if (id.isEmpty())
    {
        return;
    }

    const TransferJob *selectedJob = m_transferQueue.find(id.toStdString());
    if (selectedJob != nullptr && selectedJob->kind == TransferJobKind::Directory)
    {
        int retried = 0;
        QStringList retrySourceIds;
        for (const TransferJob &snapshot : m_transferQueue.jobs())
        {
            if (snapshot.parentId != selectedJob->id
                || (snapshot.status != TransferStatus::Failed && snapshot.status != TransferStatus::Canceled))
            {
                continue;
            }
            retrySourceIds << QString::fromStdString(snapshot.id);
        }
        for (const QString &sourceId : retrySourceIds)
        {
            TransferJob *child = m_transferQueue.find(sourceId.toStdString());
            if (child != nullptr)
            {
                child->status = TransferStatus::Pending;
                child->transferredBytes = 0;
                child->startedAtMs = 0;
                child->finishedAtMs = 0;
                child->lastProgressAtMs = 0;
                child->lastProgressBytes = 0;
                child->currentBytesPerSecond = 0.0;
                child->errorMessage.clear();
                ++retried;
            }
        }
        if (retried > 0)
        {
            appendLog("INFO", QString("已重试 %1 个目录传输子任务：%2").arg(retried).arg(id));
            refreshTransferTable();
            processTransferQueue();
        }
        return;
    }

    const QString retryId = QString::fromStdString(makeTransferJobId("retry"));
    if (m_transferQueue.retry(id.toStdString(), retryId.toStdString()) == nullptr)
    {
        return;
    }

    appendLog("INFO", QString("传输任务已重试：%1 -> %2").arg(id, retryId));
    refreshTransferTable();
    processTransferQueue();
}

/**
 * @brief 清理已完成、失败和已取消的历史传输任务。
 */
void MainWindow::clearFinishedTransferJobs()
{
    const std::size_t removed = m_transferQueue.clearFinished();
    if (removed == 0)
    {
        return;
    }

    appendLog("INFO", QString("已清理 %1 个传输历史任务").arg(removed));
    refreshTransferTable();
}

/**
 * @brief 检查远程路径是否存在，并可返回对应条目。
 * @param session 目标远程会话。
 * @param remotePath 待检查的远程路径。
 * @param item 可选的远程条目输出。
 * @return 路径存在时返回 true。
 */
bool MainWindow::remotePathExists(RemoteSession &session, const QString &remotePath, FileItem *item)
{
    const QString name = remoteBaseName(remotePath);
    const QString parent = name.isEmpty()
        ? QString("/")
        : remotePath.left(remotePath.lastIndexOf('/')).isEmpty() ? QString("/") : remotePath.left(remotePath.lastIndexOf('/'));
    if (!name.isEmpty())
    {
        try
        {
            const std::vector<FileItem> siblings = session.fileSystem->listDirectory(parent.toStdString());
            for (const FileItem &candidate : siblings)
            {
                if (QString::fromStdString(candidate.name) == name)
                {
                    if (item != nullptr)
                    {
                        *item = candidate;
                    }
                    return true;
                }
            }
        }
        catch (const std::exception &)
        {
        }
    }

    try
    {
        session.fileSystem->listDirectory(remotePath.toStdString());
        if (item != nullptr)
        {
            item->name = name.toStdString();
            item->path = remotePath.toStdString();
            item->type = FileItemType::Directory;
        }
        return true;
    }
    catch (const std::exception &)
    {
    }

    return false;
}

void MainWindow::uploadLocalFile(const QString &localPath)
{
    if (RemoteSession *session = currentRemoteSession())
    {
        uploadLocalPath(*session, localPath);
    }
    else
    {
        showWarningMessage("上传失败", "请先连接远程会话。");
    }
}

void MainWindow::uploadLocalPath(RemoteSession &session, const QString &localPath, const QString &targetDirectory)
{
    uploadLocalPaths(session, {localPath}, targetDirectory);
}

void MainWindow::uploadLocalPaths(RemoteSession &session, const QStringList &localPaths, const QString &targetDirectory)
{
    if (!session.connected || session.fileSystem == nullptr)
    {
        showWarningMessage("上传失败", "请先连接远程会话。");
        return;
    }
    enqueueRemoteDropBatch({
        session.id,
        session.fileSystem,
        normalizedRemotePath(targetDirectory.isEmpty() ? session.currentPath : targetDirectory),
        localPaths,
        false
    });
}

void MainWindow::enqueueRemoteDropBatch(RemoteDropBatch batch)
{
    if (m_closePending || batch.sourcePaths.isEmpty())
    {
        return;
    }
    batch.sourcePaths.removeDuplicates();
    m_remoteDropBatches.push_back(std::move(batch));
    processNextRemoteDropBatch();
}

void MainWindow::processNextRemoteDropBatch()
{
    if (m_closePending || m_remoteDropBatchActive || m_transferConflictDialogActive || m_remoteDropBatches.empty())
    {
        return;
    }
    m_remoteDropBatchActive = true;
    RemoteDropBatch batch = std::move(m_remoteDropBatches.front());
    m_remoteDropBatches.pop_front();

    const auto inspect = [batch](
                             std::map<QString, FileItem> &targets,
                             std::map<QString, FileItem> &sources,
                             QString &error) {
        if (batch.fileSystem == nullptr)
        {
            error = "请先连接远程会话。";
            return;
        }
        try
        {
            for (const FileItem &item : batch.fileSystem->listDirectory(batch.targetDirectory.toStdString()))
            {
                targets.emplace(QString::fromStdString(item.name), item);
            }
            if (batch.move)
            {
                std::set<QString> inspected;
                for (const QString &sourcePath : batch.sourcePaths)
                {
                    const QString parent = sourcePath.left(sourcePath.lastIndexOf('/'));
                    const QString directory = parent.isEmpty() ? QString("/") : parent;
                    if (!inspected.insert(directory).second)
                    {
                        continue;
                    }
                    for (const FileItem &item : batch.fileSystem->listDirectory(directory.toStdString()))
                    {
                        sources.emplace(joinRemotePath(directory, QString::fromStdString(item.name)), item);
                    }
                }
            }
        }
        catch (const std::exception &exception)
        {
            error = QString::fromUtf8(exception.what());
        }
    };

    if (batch.move)
    {
        std::map<QString, FileItem> targets;
        std::map<QString, FileItem> sources;
        QString error;
        inspect(targets, sources, error);
        finishRemoteDropBatch(batch, targets, sources, error);
        return;
    }

    QPointer<MainWindow> window(this);
    QThread *thread = QThread::create([window, batch, inspect]() {
        std::map<QString, FileItem> targets;
        std::map<QString, FileItem> sources;
        QString error;
        inspect(targets, sources, error);
        if (window != nullptr)
        {
            QMetaObject::invokeMethod(window.data(), [window, batch, targets = std::move(targets), error]() {
                if (window != nullptr)
                {
                    window->finishRemoteDropBatch(batch, targets, {}, error);
                }
            }, Qt::QueuedConnection);
        }
    });
    beginBackgroundTask();
    connect(thread, &QThread::finished, this, [this]() {
        finishBackgroundTask();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

void MainWindow::execTransferConflictDialog(TransferConflictDialog &dialog)
{
    m_transferConflictDialogActive = true;
    dialog.exec();
    m_transferConflictDialogActive = false;

    if (m_preparedRemoteDrop)
    {
        auto finish = std::move(m_preparedRemoteDrop);
        m_preparedRemoteDrop = {};
        QTimer::singleShot(0, this, std::move(finish));
    }
    else if (!m_remoteDropBatches.empty())
    {
        QTimer::singleShot(0, this, &MainWindow::processNextRemoteDropBatch);
    }
}

void MainWindow::finishRemoteDropBatch(
    const RemoteDropBatch &batch,
    const std::map<QString, FileItem> &targets,
    const std::map<QString, FileItem> &sources,
    const QString &error)
{
    if (m_transferConflictDialogActive)
    {
        m_preparedRemoteDrop = [this, batch, targets, sources, error]() {
            finishRemoteDropBatch(batch, targets, sources, error);
        };
        return;
    }

    const auto getSession = [this, &batch]() -> RemoteSession * {
        RemoteSession *session = remoteSessionById(batch.sessionId.toStdString());
        if (m_closePending || session == nullptr || !session->connected || session->fileSystem != batch.fileSystem)
        {
            return nullptr;
        }
        return session;
    };
    const QString errorTitle = batch.move ? "远程移动失败" : "上传失败";
    const auto resolve = [&]() {
        if (m_closePending)
        {
            return;
        }
        if (!error.isEmpty())
        {
            showWarningMessage(errorTitle, userFacingRemoteError(error));
            return;
        }
        if (getSession() == nullptr)
        {
            return;
        }

        struct Item
        {
            TransferConflictDialog::ItemDetails source;
            bool isRegularFile = false;
        };
        std::vector<Item> items;
        QStringList errors;
        for (const QString &path : batch.sourcePaths)
        {
            if (batch.move)
            {
                if (path == joinRemotePath(batch.targetDirectory, remoteBaseName(path)))
                {
                    continue;
                }
                if (isSameOrDescendantRemotePath(path, batch.targetDirectory))
                {
                    errors.append(QString("不能把远程项目移动到自身或子目录：%1").arg(path));
                    continue;
                }
                const auto source = sources.find(path);
                if (source == sources.end())
                {
                    errors.append(QString("远程项目不可用：%1").arg(path));
                    continue;
                }
                auto details = remoteConflictDetails(source->second, path);
                details.path = path;
                items.push_back({std::move(details), source->second.type == FileItemType::File});
            }
            else
            {
                const QFileInfo source(path);
                if (!source.isFile() && !source.isDir())
                {
                    errors.append(QString("本地项目不可用：%1").arg(path));
                    continue;
                }
                items.push_back({localConflictDetails(source), source.isFile()});
            }
        }

        using Action = TransferConflictDialog::Action;
        struct PlannedItem
        {
            const Item *item;
            QString targetPath;
            bool replace;
        };
        std::vector<PlannedItem> plan;
        std::map<QString, TransferConflictDialog::ItemDetails> reservedTargets;
        std::multiset<QString> remainingNames;
        for (const Item &item : items)
        {
            remainingNames.insert(item.source.name);
        }

        const auto reserveTransferTargets = [&]() {
            for (const TransferJob &job : m_transferQueue.jobs())
            {
                if (job.direction != TransferDirection::Upload || job.sessionId != batch.sessionId.toStdString()
                    || (job.status != TransferStatus::Preparing && job.status != TransferStatus::Pending
                        && job.status != TransferStatus::Running && job.status != TransferStatus::Canceling))
                {
                    continue;
                }
                const QString path = QString::fromStdString(job.remotePath);
                const QString name = remoteBaseName(path);
                if (path != joinRemotePath(batch.targetDirectory, name))
                {
                    continue;
                }
                TransferConflictDialog::ItemDetails details;
                details.name = name;
                details.path = path;
                details.kind = job.kind == TransferJobKind::Directory || job.kind == TransferJobKind::DirectoryReplacement
                    ? TransferConflictDialog::ItemKind::Directory : TransferConflictDialog::ItemKind::File;
                details.size = job.totalBytes;
                reservedTargets.emplace(name, std::move(details));
            }
        };
        reserveTransferTargets();

        Action batchAction = Action::Cancel;
        std::optional<TransferConflictDialog::ItemKind> batchOverwriteKind;
        for (const Item &item : items)
        {
            const auto &source = item.source;
            const bool directory = source.kind == TransferConflictDialog::ItemKind::Directory;
            const QString &originalName = source.name;
            remainingNames.erase(remainingNames.find(originalName));
            QString targetName = originalName;
            const auto existing = targets.find(originalName);
            const auto reserved = reservedTargets.find(originalName);
            bool replace = false;
            if (existing != targets.end() || reserved != reservedTargets.end())
            {
                const bool allowOverwrite = reserved == reservedTargets.end() && existing != targets.end()
                    && (item.isRegularFile ? existing->second.type == FileItemType::File
                                           : directory && !batch.move && existing->second.type == FileItemType::Directory);
                TransferConflictDialog::Options options;
                options.direction = batch.move ? TransferConflictDialog::Direction::Move : TransferConflictDialog::Direction::Upload;
                options.source = source;
                options.target = existing != targets.end()
                    ? remoteConflictDetails(existing->second, joinRemotePath(batch.targetDirectory, originalName))
                    : reserved->second;
                options.allowOverwrite = allowOverwrite;
                options.allowApplyToAll = std::any_of(remainingNames.begin(), remainingNames.end(), [&](const QString &name) {
                    return targets.count(name) != 0 || reservedTargets.count(name) != 0 || remainingNames.count(name) > 1;
                });
                const auto targetNameExists = [&](const QString &name) {
                    return targets.count(name) != 0 || reservedTargets.count(name) != 0 || remainingNames.count(name) != 0;
                };
                options.suggestedName = suggestConflictName(originalName, directory, targetNameExists);
                options.validateRename = [&](const QString &name) -> QString {
                    if (!panel_shared::isValidRemoteName(name))
                    {
                        return "请输入有效的文件或文件夹名称。";
                    }
                    if (targetNameExists(name))
                    {
                        return QString("目标名称已被占用：%1").arg(name);
                    }
                    return {};
                };
                options.renameHint = options.validateRename(options.suggestedName);
                options.allowAutomaticRename = options.renameHint.isEmpty();
                options.startWithRename = batchAction == Action::Rename;

                TransferConflictDialog::Decision decision;
                if (batchAction == Action::Skip
                    || (batchAction == Action::Overwrite && allowOverwrite && batchOverwriteKind == source.kind))
                {
                    decision.action = batchAction;
                }
                else if (batchAction == Action::Rename && options.allowAutomaticRename)
                {
                    decision.action = Action::Rename;
                    decision.newName = options.suggestedName;
                }
                else if (m_dialogsSuppressedForTesting)
                {
                    decision.action = options.allowAutomaticRename ? Action::Rename : Action::Skip;
                    decision.newName = options.suggestedName;
                }
                else
                {
                    TransferConflictDialog dialog(options, this);
                    execTransferConflictDialog(dialog);
                    decision = dialog.decision();
                }

                if (decision.action == Action::Cancel || getSession() == nullptr)
                {
                    appendLog("INFO", batch.move ? "已取消本批远程移动。" : "已取消本批上传。");
                    return;
                }
                if (decision.applyToAll)
                {
                    batchAction = decision.action;
                    if (batchAction == Action::Overwrite)
                    {
                        batchOverwriteKind = source.kind;
                    }
                }
                if (decision.action == Action::Skip)
                {
                    appendLog("INFO", QString("已跳过同名项目：%1").arg(source.path));
                    continue;
                }
                replace = decision.action == Action::Overwrite;
                if (decision.action == Action::Rename)
                {
                    targetName = decision.newName;
                }
            }

            const QString targetPath = joinRemotePath(batch.targetDirectory, targetName);
            auto reservedDetails = source;
            reservedDetails.name = targetName;
            reservedDetails.path = targetPath;
            reservedTargets.emplace(targetName, std::move(reservedDetails));
            plan.push_back({&item, targetPath, replace});
        }

        RemoteSession *session = getSession();
        if (session == nullptr)
        {
            return;
        }
        bool refreshRemote = false;
        for (const PlannedItem &entry : plan)
        {
            const auto &source = entry.item->source;
            if (!batch.move)
            {
                const QFileInfo localInfo(source.path);
                if (source.kind == TransferConflictDialog::ItemKind::Directory ? !localInfo.isDir() : !localInfo.isFile())
                {
                    errors.append(QString("本地项目不可用：%1").arg(source.path));
                    continue;
                }
                queuePreparedUpload(*session, localInfo, entry.targetPath, entry.replace);
                continue;
            }
            if (entry.replace && hasRunningTransferForSession(batch.sessionId, /* includeDirectoryLoads */ false))
            {
                errors.append(QString("远程会话正在传输或修改文件，无法移动覆盖：%1").arg(entry.targetPath));
                continue;
            }
            RemoteOperationResult result;
            if (entry.replace)
            {
                result = file_replacement::moveFileReplacing(
                    *batch.fileSystem, source.path.toStdString(), entry.targetPath.toStdString());
            }
            else
            {
                result = checkUnusedRemoteTarget(*batch.fileSystem, entry.targetPath);
                if (result.success)
                {
                    result = batch.fileSystem->rename(source.path.toStdString(), entry.targetPath.toStdString());
                }
            }
            refreshRemote = refreshRemote || result.success || entry.replace;
            if (result.success)
            {
                appendLog("INFO", QString("远程项目已移动：%1 -> %2").arg(source.path, entry.targetPath));
            }
            else
            {
                errors.append(QString("%1：%2").arg(source.name, QString::fromStdString(result.message)));
            }
        }
        if (refreshRemote)
        {
            loadRemotePath(*session, session->currentPath, false);
        }
        if (!batch.move)
        {
            processTransferQueue();
        }
        if (!errors.isEmpty())
        {
            const QString detail = errors.join('\n');
            appendLog("ERROR", detail);
            showWarningMessage(errorTitle, detail);
        }
    };
    resolve();
    m_remoteDropBatchActive = false;
    if (!m_remoteDropBatches.empty())
    {
        QTimer::singleShot(0, this, &MainWindow::processNextRemoteDropBatch);
    }
}

void MainWindow::queuePreparedUpload(RemoteSession &session, const QFileInfo &source, const QString &targetPath, bool replace)
{
    const QString localPath = source.absoluteFilePath();
    if (source.isDir() && !replace)
    {
        const QString parentJobId = enqueueDirectoryTransferParent(
            TransferDirection::Upload, source.fileName(), localPath, targetPath, session);
        startLocalDirectoryUploadPreparation(session, localPath, targetPath, parentJobId);
        return;
    }

    TransferJob job;
    job.id = makeTransferJobId(source.isDir() ? "upload-dir-replace" : "upload");
    job.name = source.fileName().toStdString();
    job.kind = source.isDir() ? TransferJobKind::DirectoryReplacement : TransferJobKind::File;
    job.direction = TransferDirection::Upload;
    job.status = TransferStatus::Pending;
    job.localPath = localPath.toStdString();
    job.remotePath = targetPath.toStdString();
    job.sessionId = session.id.toStdString();
    job.sessionName = session.displayName.toStdString();
    job.totalBytes = source.isDir() ? 0 : source.size();
    job.startedAtMs = currentEpochMillis();
    job.replaceExisting = replace;
    enqueueTransferJob(job);
}

/**
 * @brief 异步扫描本地目录，并生成目录上传子任务。
 * @param session 目标远程会话。
 * @param localDirectoryPath 本地目录根路径。
 * @param remoteDirectoryPath 远程目录根路径。
 * @param parentJobId 目录父任务 id。
 */
void MainWindow::startLocalDirectoryUploadPreparation(RemoteSession &session, const QString &localDirectoryPath, const QString &remoteDirectoryPath, const QString &parentJobId)
{
    if (!session.connected || session.fileSystem == nullptr)
    {
        handlePreparedDirectoryTransfer(parentJobId, {}, "请先连接远程会话。");
        return;
    }

    const std::shared_ptr<RemoteFileSystem> fileSystem = session.fileSystem;
    const QString sessionId = session.id;
    const QString sessionName = session.displayName;
    QPointer<MainWindow> window(this);

    QThread *thread = QThread::create([window, fileSystem, sessionId, sessionName, localDirectoryPath, remoteDirectoryPath, parentJobId]() {
        std::vector<TransferJob> pendingJobs;
        QString errorMessage;
        auto lastFlush = std::chrono::steady_clock::now();

        auto flushJobs = [&]() {
            if (pendingJobs.empty() || window == nullptr)
            {
                return;
            }
            std::vector<TransferJob> jobs;
            jobs.swap(pendingJobs);
            QMetaObject::invokeMethod(window.data(), [window, parentJobId, jobs = std::move(jobs)]() {
                if (window != nullptr)
                {
                    window->appendPreparedDirectoryTransferJobs(parentJobId, jobs);
                }
            }, Qt::QueuedConnection);
            lastFlush = std::chrono::steady_clock::now();
        };

        auto ensureDirectory = [fileSystem](const QString &path, QString *error) {
            const RemoteOperationResult result = fileSystem->createDirectory(path.toStdString());
            if (result.success)
            {
                return true;
            }
            try
            {
                fileSystem->listDirectory(path.toStdString());
                return true;
            }
            catch (const std::exception &exception)
            {
                if (error != nullptr)
                {
                    *error = QString("远程目录创建失败：%1；确认目录失败：%2")
                        .arg(QString::fromStdString(result.message), QString::fromUtf8(exception.what()));
                }
                return false;
            }
        };

        const QFileInfo rootInfo(localDirectoryPath);
        RemoteOperationResult rootResult;
        if (!rootInfo.isDir())
        {
            rootResult = {false, QString("本地目录不存在：%1").arg(localDirectoryPath).toStdString()};
        }
        else
        {
            rootResult = checkUnusedRemoteTarget(*fileSystem, remoteDirectoryPath);
            if (rootResult.success)
            {
                rootResult = fileSystem->createDirectory(remoteDirectoryPath.toStdString());
            }
        }
        if (!rootResult.success)
        {
            errorMessage = QString::fromStdString(rootResult.message);
        }
        else
        {
            QDirIterator iterator(
                localDirectoryPath,
                QDir::AllEntries | QDir::NoDotAndDotDot,
                QDirIterator::Subdirectories);
            const QDir rootDir(localDirectoryPath);
            while (iterator.hasNext())
            {
                const QString localPath = iterator.next();
                const QFileInfo info(localPath);
                const QString relativePath = rootDir.relativeFilePath(localPath);
                const QString remotePath = joinRemotePath(remoteDirectoryPath, relativePath);
                if (info.isDir())
                {
                    if (!ensureDirectory(remotePath, &errorMessage))
                    {
                        break;
                    }
                    continue;
                }
                if (!info.isFile())
                {
                    continue;
                }

                TransferJob job;
                job.id = makeTransferJobId("upload");
                job.name = info.fileName().toStdString();
                job.kind = TransferJobKind::File;
                job.parentId = parentJobId.toStdString();
                job.direction = TransferDirection::Upload;
                job.status = TransferStatus::Pending;
                job.localPath = localPath.toStdString();
                job.remotePath = remotePath.toStdString();
                job.sessionId = sessionId.toStdString();
                job.sessionName = sessionName.toStdString();
                job.totalBytes = info.size();
                job.transferredBytes = 0;
                pendingJobs.push_back(std::move(job));
                const auto now = std::chrono::steady_clock::now();
                if (pendingJobs.size() >= 16
                    || std::chrono::duration_cast<std::chrono::milliseconds>(now - lastFlush).count() >= 100)
                {
                    flushJobs();
                }
            }
        }

        flushJobs();
        if (window != nullptr)
        {
            QMetaObject::invokeMethod(window.data(), [window, parentJobId, errorMessage]() {
                if (window != nullptr)
                {
                    window->finishPreparedDirectoryTransfer(parentJobId, errorMessage);
                }
            }, Qt::QueuedConnection);
        }
    });
    beginBackgroundTask();
    connect(thread, &QThread::finished, this, [this]() {
        finishBackgroundTask();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

/**
 * @brief 创建单文件下载任务，并启动传输队列。
 * @param session 目标远程会话。
 * @param remotePath 远程文件路径。
 */
void MainWindow::downloadRemoteFile(RemoteSession &session, const QString &remotePath, const QString &targetDirectory)
{
    if (!session.connected)
    {
        showWarningMessage("下载失败", "请先连接远程会话。");
        return;
    }
    if (m_localPanel == nullptr || m_localPanel->currentPath().isEmpty())
    {
        showWarningMessage("下载失败", "本地目录不可用。");
        return;
    }

    const QFileInfo remoteInfo(remotePath);
    const QString destinationDirectory = targetDirectory.isEmpty() ? m_localPanel->currentPath() : targetDirectory;
    QString localPath = QDir(destinationDirectory).filePath(remoteInfo.fileName());
    bool replaceExisting = false;
    if (QFileInfo::exists(localPath))
    {
        const QFileInfo targetInfo(localPath);
        const auto targetNameExists = [&](const QString &candidateName) {
            return QFileInfo::exists(QDir(destinationDirectory).filePath(candidateName));
        };
        FileItem remoteItem;
        remoteItem.name = remoteInfo.fileName().toStdString();
        remoteItem.path = remotePath.toStdString();
        remoteItem.type = FileItemType::File;
        const bool foundInPanel = session.panel != nullptr
            && session.panel->remoteItem(remotePath, &remoteItem);
        if (!foundInPanel)
        {
            remotePathExists(session, remotePath, &remoteItem);
        }

        TransferConflictDialog::Options options;
        options.direction = TransferConflictDialog::Direction::Download;
        options.source = remoteConflictDetails(remoteItem, remotePath);
        options.target = localConflictDetails(targetInfo);
        options.allowOverwrite = targetInfo.isFile() && !targetInfo.isSymLink();
        options.allowApplyToAll = false;
        options.suggestedName = suggestConflictName(remoteInfo.fileName(), false, targetNameExists);

        options.validateRename = [&](const QString &name) -> QString {
            if (!panel_shared::isValidRemoteName(name))
            {
                return "请输入有效的文件或文件夹名称。";
            }
            if (targetNameExists(name))
            {
                return QString("目标名称已被占用：%1").arg(name);
            }
            return {};
        };
        options.renameHint = options.validateRename(options.suggestedName);

        TransferConflictDialog::Decision decision;
        if (m_dialogsSuppressedForTesting)
        {
            decision.action = options.renameHint.isEmpty()
                ? TransferConflictDialog::Action::Rename : TransferConflictDialog::Action::Skip;
            decision.newName = options.suggestedName;
        }
        else
        {
            TransferConflictDialog dialog(options, this);
            execTransferConflictDialog(dialog);
            decision = dialog.decision();
        }
        if (decision.action == TransferConflictDialog::Action::Cancel)
        {
            appendLog("INFO", QString("用户取消下载：%1").arg(remotePath));
            return;
        }
        if (decision.action == TransferConflictDialog::Action::Skip)
        {
            appendLog("INFO", QString("已跳过下载，目标存在：%1").arg(localPath));
            return;
        }
        replaceExisting = decision.action == TransferConflictDialog::Action::Overwrite;
        if (decision.action == TransferConflictDialog::Action::Rename)
        {
            localPath = QDir(destinationDirectory).filePath(decision.newName);
        }
    }

    TransferJob job;
    job.id = makeTransferJobId("download");
    job.name = remoteInfo.fileName().toStdString();
    job.direction = TransferDirection::Download;
    job.status = TransferStatus::Pending;
    job.localPath = localPath.toStdString();
    job.remotePath = remotePath.toStdString();
    job.sessionId = session.id.toStdString();
    job.sessionName = session.displayName.toStdString();
    job.replaceExisting = replaceExisting;
    enqueueTransferJob(job);
    processTransferQueue();
}

/**
 * @brief 在当前远程会话中下载单个远程文件。
 * @param remotePath 远程文件路径。
 */
void MainWindow::downloadRemoteFile(const QString &remotePath)
{
    RemoteSession *session = currentRemoteSession();
    if (session != nullptr)
    {
        downloadRemoteFile(*session, remotePath);
    }
    else
    {
        showWarningMessage("下载失败", "请先连接远程会话。");
    }
}

/**
 * @brief 下载远程目录，并创建目录传输父任务。
 * @param session 目标远程会话。
 * @param remotePath 远程目录路径。
 */
void MainWindow::downloadRemotePath(RemoteSession &session, const QString &remotePath, const QString &targetDirectory)
{
    if (m_localPanel == nullptr || m_localPanel->currentPath().isEmpty())
    {
        showWarningMessage("下载失败", "本地目录不可用。");
        return;
    }

    const QString destinationDirectory = targetDirectory.isEmpty() ? m_localPanel->currentPath() : targetDirectory;
    QString localPath = QDir(destinationDirectory).filePath(remoteBaseName(remotePath));
    bool replaceExisting = false;
    if (QFileInfo::exists(localPath))
    {
        const QFileInfo targetInfo(localPath);
        const auto targetNameExists = [&](const QString &candidateName) {
            return QFileInfo::exists(QDir(destinationDirectory).filePath(candidateName));
        };
        FileItem remoteItem;
        remoteItem.name = remoteBaseName(remotePath).toStdString();
        remoteItem.path = remotePath.toStdString();
        remoteItem.type = FileItemType::Directory;
        const bool foundInPanel = session.panel != nullptr
            && session.panel->remoteItem(remotePath, &remoteItem);
        if (!foundInPanel)
        {
            remotePathExists(session, remotePath, &remoteItem);
        }

        TransferConflictDialog::Options options;
        options.direction = TransferConflictDialog::Direction::Download;
        options.source = remoteConflictDetails(remoteItem, remotePath);
        options.target = localConflictDetails(targetInfo);
        options.allowOverwrite = targetInfo.isDir() && !targetInfo.isSymLink();
        options.allowApplyToAll = false;
        options.suggestedName = suggestConflictName(remoteBaseName(remotePath), true, targetNameExists);

        options.validateRename = [&](const QString &name) -> QString {
            if (!panel_shared::isValidRemoteName(name))
            {
                return "请输入有效的文件或文件夹名称。";
            }
            if (targetNameExists(name))
            {
                return QString("目标名称已被占用：%1").arg(name);
            }
            return {};
        };
        options.renameHint = options.validateRename(options.suggestedName);

        TransferConflictDialog::Decision decision;
        if (m_dialogsSuppressedForTesting)
        {
            decision.action = options.renameHint.isEmpty()
                ? TransferConflictDialog::Action::Rename : TransferConflictDialog::Action::Skip;
            decision.newName = options.suggestedName;
        }
        else
        {
            TransferConflictDialog dialog(options, this);
            execTransferConflictDialog(dialog);
            decision = dialog.decision();
        }
        if (decision.action == TransferConflictDialog::Action::Cancel)
        {
            appendLog("INFO", QString("用户取消目录下载：%1").arg(remotePath));
            return;
        }
        if (decision.action == TransferConflictDialog::Action::Skip)
        {
            appendLog("INFO", QString("已跳过目录下载，目标存在：%1").arg(localPath));
            return;
        }
        replaceExisting = decision.action == TransferConflictDialog::Action::Overwrite;
        if (decision.action == TransferConflictDialog::Action::Rename)
        {
            localPath = QDir(destinationDirectory).filePath(decision.newName);
        }
    }
    if (replaceExisting)
    {
        TransferJob job;
        job.id = makeTransferJobId("download-directory-replacement");
        job.name = remoteBaseName(remotePath).toStdString();
        job.kind = TransferJobKind::DirectoryReplacement;
        job.direction = TransferDirection::Download;
        job.status = TransferStatus::Pending;
        job.localPath = localPath.toStdString();
        job.remotePath = remotePath.toStdString();
        job.sessionId = session.id.toStdString();
        job.sessionName = session.displayName.toStdString();
        job.replaceExisting = true;
        enqueueTransferJob(job);
        processTransferQueue();
        return;
    }
    const QString parentJobId = enqueueDirectoryTransferParent(
        TransferDirection::Download,
        remoteBaseName(remotePath),
        localPath,
        remotePath,
        session);
    startRemoteDirectoryDownloadPreparation(session, remotePath, localPath, parentJobId);
}

/**
 * @brief 异步扫描远程目录，并生成目录下载子任务。
 * @param session 目标远程会话。
 * @param remoteDirectoryPath 远程目录根路径。
 * @param localDirectoryPath 本地目录根路径。
 * @param parentJobId 目录父任务 id。
 */
void MainWindow::startRemoteDirectoryDownloadPreparation(RemoteSession &session, const QString &remoteDirectoryPath, const QString &localDirectoryPath, const QString &parentJobId)
{
    if (!session.connected || session.fileSystem == nullptr)
    {
        handlePreparedDirectoryTransfer(parentJobId, {}, "请先连接远程会话。");
        return;
    }

    const std::shared_ptr<RemoteFileSystem> fileSystem = session.fileSystem;
    const QString sessionId = session.id;
    const QString sessionName = session.displayName;
    QPointer<MainWindow> window(this);

    QThread *thread = QThread::create([window, fileSystem, sessionId, sessionName, remoteDirectoryPath, localDirectoryPath, parentJobId]() {
        std::vector<TransferJob> jobs;
        QString errorMessage;

        std::function<bool(const QString &, const QString &)> collectDirectory;
        collectDirectory = [&](const QString &remotePath, const QString &localPath) {
            std::vector<FileItem> children;
            try
            {
                children = fileSystem->listDirectory(remotePath.toStdString());
            }
            catch (const std::exception &exception)
            {
                errorMessage = QString::fromUtf8(exception.what());
                return false;
            }

            if (!QDir().mkpath(localPath))
            {
                errorMessage = QString("无法创建本地目录：%1").arg(localPath);
                return false;
            }

            for (const FileItem &child : children)
            {
                const QString childRemotePath = QString::fromStdString(child.path);
                const QString childLocalPath = QDir(localPath).filePath(QString::fromStdString(child.name));
                if (child.type == FileItemType::Directory)
                {
                    if (!collectDirectory(childRemotePath, childLocalPath))
                    {
                        return false;
                    }
                    continue;
                }
                if (child.type != FileItemType::File && child.type != FileItemType::Other)
                {
                    continue;
                }

                TransferJob job;
                job.id = makeTransferJobId("download");
                job.name = QString::fromStdString(child.name).toStdString();
                job.kind = TransferJobKind::File;
                job.parentId = parentJobId.toStdString();
                job.direction = TransferDirection::Download;
                job.status = TransferStatus::Pending;
                job.localPath = childLocalPath.toStdString();
                job.remotePath = childRemotePath.toStdString();
                job.sessionId = sessionId.toStdString();
                job.sessionName = sessionName.toStdString();
                job.totalBytes = child.size;
                job.transferredBytes = 0;
                jobs.push_back(std::move(job));
            }

            return true;
        };

        collectDirectory(remoteDirectoryPath, localDirectoryPath);

        if (window != nullptr)
        {
            QMetaObject::invokeMethod(window.data(), [window, parentJobId, jobs = std::move(jobs), errorMessage]() {
                if (window != nullptr)
                {
                    window->handlePreparedDirectoryTransfer(parentJobId, jobs, errorMessage);
                }
            }, Qt::QueuedConnection);
        }
    });
    beginBackgroundTask();
    connect(thread, &QThread::finished, this, [this]() {
        finishBackgroundTask();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

/**
 * @brief 接收目录上传或下载预处理结果，并将子任务加入队列。
 * @param parentJobId 目录父任务 id。
 * @param jobs 预处理生成的子文件任务。
 * @param errorMessage 预处理失败时的错误信息。
 */
void MainWindow::appendPreparedDirectoryTransferJobs(const QString &parentJobId, const std::vector<TransferJob> &jobs)
{
    const std::string parentJobIdString = parentJobId.toStdString();
    TransferJob *parent = m_transferQueue.find(parentJobIdString);
    if (parent == nullptr
        || parent->status == TransferStatus::Canceled
        || parent->status == TransferStatus::Canceling)
    {
        refreshTransferTable();
        return;
    }

    for (const TransferJob &job : jobs)
    {
        m_transferQueue.enqueue(job);
    }
    scheduleTransferTableRefresh();
    processTransferQueue();
}

void MainWindow::finishPreparedDirectoryTransfer(const QString &parentJobId, const QString &errorMessage)
{
    const std::string parentJobIdString = parentJobId.toStdString();
    TransferJob *parent = m_transferQueue.find(parentJobIdString);
    if (parent == nullptr
        || parent->status == TransferStatus::Canceled
        || parent->status == TransferStatus::Canceling)
    {
        refreshTransferTable();
        return;
    }

    parent->preparationFinished = true;
    if (!errorMessage.trimmed().isEmpty())
    {
        parent->preparationFailed = true;
        parent->status = TransferStatus::Failed;
        parent->finishedAtMs = currentEpochMillis();
        parent->errorMessage = errorMessage.toStdString();
        for (const TransferJob &snapshot : m_transferQueue.jobs())
        {
            if (snapshot.parentId == parentJobIdString)
            {
                m_transferQueue.cancel(snapshot.id, "目录准备失败，已停止后续传输");
                const auto cancelFlag = m_transferCancelFlags.find(snapshot.id);
                if (cancelFlag != m_transferCancelFlags.end() && cancelFlag->second != nullptr)
                {
                    cancelFlag->second->store(true);
                }
            }
        }
        refreshTransferTable();
        appendLog("ERROR", QString("目录传输准备失败：%1").arg(errorMessage));
        const bool localFailure = errorMessage.startsWith("本地") || errorMessage.startsWith("无法创建本地");
        showWarningMessage(
            parent->direction == TransferDirection::Upload ? "上传文件夹失败" : "下载文件夹失败",
            localFailure ? errorMessage : userFacingRemoteError(errorMessage));
        return;
    }

    const bool hasChildren = std::any_of(
        m_transferQueue.jobs().begin(),
        m_transferQueue.jobs().end(),
        [&parentJobIdString](const TransferJob &job) {
            return job.parentId == parentJobIdString;
        });
    if (!hasChildren)
    {
        parent->status = TransferStatus::Completed;
        parent->finishedAtMs = currentEpochMillis();
        parent->errorMessage = "0 / 0 个文件";
        if (parent->direction == TransferDirection::Upload)
        {
            RemoteSession *session = remoteSessionById(parent->sessionId);
            if (session != nullptr && session->connected)
            {
                loadRemotePath(*session, session->currentPath, false);
            }
        }
        else if (m_localPanel != nullptr)
        {
            m_localPanel->refresh();
        }
    }
    refreshTransferTable();
    processTransferQueue();
}

void MainWindow::handlePreparedDirectoryTransfer(const QString &parentJobId, const std::vector<TransferJob> &jobs, const QString &errorMessage)
{
    appendPreparedDirectoryTransferJobs(parentJobId, jobs);
    finishPreparedDirectoryTransfer(parentJobId, errorMessage);
}

/**
 * @brief 同步扫描远程目录并将下载子任务加入队列。
 * @param session 目标远程会话。
 * @param remoteDirectoryPath 远程目录根路径。
 * @param localDirectoryPath 本地目录根路径。
 * @param parentJobId 目录父任务 id。
 * @param errorMessage 可选错误输出。
 * @return 子任务入队成功返回 true。
 */
bool MainWindow::enqueueRemoteDirectoryDownload(RemoteSession &session, const QString &remoteDirectoryPath, const QString &localDirectoryPath, const QString &parentJobId, QString *errorMessage)
{
    if (!session.connected)
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = "请先连接远程会话。";
        }
        return false;
    }

    std::vector<FileItem> children;
    try
    {
        children = session.fileSystem->listDirectory(remoteDirectoryPath.toStdString());
    }
    catch (const std::exception &error)
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = QString::fromUtf8(error.what());
        }
        return false;
    }

    if (!QDir().mkpath(localDirectoryPath))
    {
        if (errorMessage != nullptr)
        {
            *errorMessage = QString("无法创建本地目录：%1").arg(localDirectoryPath);
        }
        return false;
    }

    for (const FileItem &child : children)
    {
        const QString childRemotePath = QString::fromStdString(child.path);
        const QString childLocalPath = QDir(localDirectoryPath).filePath(QString::fromStdString(child.name));
        if (child.type == FileItemType::Directory)
        {
            if (!enqueueRemoteDirectoryDownload(session, childRemotePath, childLocalPath, parentJobId, errorMessage))
            {
                return false;
            }
            continue;
        }

        if (child.type != FileItemType::File && child.type != FileItemType::Other)
        {
            continue;
        }

        TransferJob job;
        job.id = makeTransferJobId("download");
        job.name = QString::fromStdString(child.name).toStdString();
        job.kind = TransferJobKind::File;
        job.parentId = parentJobId.toStdString();
        job.direction = TransferDirection::Download;
        job.status = TransferStatus::Pending;
        job.localPath = childLocalPath.toStdString();
        job.remotePath = childRemotePath.toStdString();
        job.sessionId = session.id.toStdString();
        job.sessionName = session.displayName.toStdString();
        job.totalBytes = child.size;
        enqueueTransferJob(job);
    }

    return true;
}

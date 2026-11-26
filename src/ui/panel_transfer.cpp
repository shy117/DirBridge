#include "ui/FilePanel.h"
#include "ui/panel_shared.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QDropEvent>
#include <QDrag>
#include <QDir>
#include <QDateTime>
#include <QEvent>
#include <QFileInfo>
#include <QHeaderView>
#include <QHash>
#include <QLabel>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMap>
#include <QMimeData>
#include <QMouseEvent>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStorageInfo>
#include <QStyle>
#include <QSet>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QToolTip>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QUrl>
#include <QCursor>

#include <algorithm>

using namespace panel_shared;

namespace
{
class NavigationItem final : public QTableWidgetItem
{
public:
    using QTableWidgetItem::QTableWidgetItem;

    bool operator<(const QTableWidgetItem &other) const override
    {
        const bool leftParent = data(FilePanel::ItemKindRole).toInt()
            == static_cast<int>(FilePanel::ItemKind::ParentDirectory);
        const bool rightParent = other.data(FilePanel::ItemKindRole).toInt()
            == static_cast<int>(FilePanel::ItemKind::ParentDirectory);
        if (leftParent != rightParent)
        {
            return leftParent;
        }
        return QTableWidgetItem::operator<(other);
    }
};

bool isParentDirectoryItem(const QTableWidgetItem *item)
{
    return item != nullptr
        && item->data(FilePanel::ItemKindRole).toInt()
            == static_cast<int>(FilePanel::ItemKind::ParentDirectory);
}

QString remoteParentPath(QString path)
{
    while (path.size() > 1 && path.endsWith('/'))
    {
        path.chop(1);
    }
    const int slashIndex = path.lastIndexOf('/');
    return slashIndex <= 0 ? QString("/") : path.left(slashIndex);
}

QString formattedModifiedTime(const QString &value)
{
    if (value.simplified().isEmpty())
    {
        return {};
    }
    const QDateTime parsed = parseRemoteModifiedTime(value);
    return parsed.isValid() ? parsed.toString("yyyy/MM/dd HH:mm:ss") : value;
}

QString normalizedLocalPath(const QString &path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absoluteFilePath()));
}

bool sameLocalPath(const QString &left, const QString &right)
{
    return normalizedLocalPath(left).compare(normalizedLocalPath(right), Qt::CaseInsensitive) == 0;
}

bool isPathInside(const QString &candidate, const QString &parent)
{
    const QString normalizedCandidate = normalizedLocalPath(candidate);
    QString normalizedParent = normalizedLocalPath(parent);
    if (sameLocalPath(normalizedCandidate, normalizedParent))
    {
        return true;
    }
    if (!normalizedParent.endsWith('/'))
    {
        normalizedParent.append('/');
    }
    return normalizedCandidate.startsWith(normalizedParent, Qt::CaseInsensitive);
}

QString localVolumeRoot(const QString &path)
{
    const QStorageInfo storage(path);
    if (storage.isValid() && !storage.rootPath().isEmpty())
    {
        return QDir::cleanPath(QDir::fromNativeSeparators(storage.rootPath()));
    }
    return QDir::cleanPath(QDir::fromNativeSeparators(QFileInfo(path).absolutePath()));
}

bool isSameLocalVolume(const QString &left, const QString &right)
{
    return localVolumeRoot(left).compare(localVolumeRoot(right), Qt::CaseInsensitive) == 0;
}

bool removeLocalPathRecursively(const QString &path)
{
    const QFileInfo info(path);
    if (!info.exists())
    {
        return true;
    }
    if (info.isDir() && !info.isSymLink())
    {
        return QDir(path).removeRecursively();
    }
    return QFile::remove(path);
}

bool copyLocalPathRecursively(const QString &sourcePath, const QString &targetPath)
{
    const QFileInfo sourceInfo(sourcePath);
    if (sourceInfo.isDir() && !sourceInfo.isSymLink())
    {
        if (!QDir().mkpath(targetPath))
        {
            return false;
        }

        const QDir sourceDirectory(sourcePath);
        const QFileInfoList children = sourceDirectory.entryInfoList(
            QDir::AllEntries | QDir::NoDotAndDotDot,
            QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
        for (const QFileInfo &child : children)
        {
            const QString childTarget = QDir(targetPath).filePath(child.fileName());
            if (!copyLocalPathRecursively(child.absoluteFilePath(), childTarget))
            {
                return false;
            }
        }
        return true;
    }

    return QFile::copy(sourcePath, targetPath);
}

QString dropTargetDisplayName(const QString &path)
{
    const QString normalized = QDir::cleanPath(QDir::fromNativeSeparators(path));
    const QString name = QFileInfo(normalized).fileName();
    return name.isEmpty() ? QDir::toNativeSeparators(normalized) : name;
}

QString localConflictRenameCandidate(const QFileInfo &sourceInfo, int index)
{
    const QString suffix = sourceInfo.isDir() ? QString() : sourceInfo.completeSuffix();
    QString baseName = sourceInfo.isDir() || suffix.isEmpty()
        ? sourceInfo.fileName()
        : sourceInfo.fileName().left(sourceInfo.fileName().size() - suffix.size() - 1);
    if (baseName.isEmpty())
    {
        baseName = sourceInfo.fileName();
    }
    const QString marker = QString(" (%1)").arg(index);
    return suffix.isEmpty()
        ? baseName + marker
        : baseName + marker + "." + suffix;
}
} // namespace

/**
 * @brief 处理文件表格视口上的拖拽和投放事件。
 * @param watched 事件接收对象。
 * @param event 待处理事件。
 * @return 事件已被面板消费时返回 true。
 */
bool FilePanel::eventFilter(QObject *watched, QEvent *event)
{
    const bool isTable = m_table != nullptr && watched == m_table;
    const bool isTableViewport = m_table != nullptr && watched == m_table->viewport();
    const bool isLocalTreeViewport = m_localTree != nullptr && watched == m_localTree->viewport();
    const bool isRemoteTreeViewport = m_remoteTree != nullptr && watched == m_remoteTree->viewport();
    const bool isDropViewport = isTableViewport || isLocalTreeViewport || isRemoteTreeViewport;
    if ((isTable || isTableViewport) && event->type() == QEvent::KeyPress)
    {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        const Qt::KeyboardModifiers modifiers = keyEvent->modifiers() & Qt::KeyboardModifierMask;
        if (modifiers == Qt::NoModifier
            && (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter))
        {
            const int row = m_table->currentRow();
            QTableWidgetItem *nameItem = row < 0 ? nullptr : m_table->item(row, 0);
            if (isParentDirectoryItem(nameItem))
            {
                const QString parentPath = nameItem->data(Qt::UserRole).toString();
                if (m_mode == Mode::RemotePlaceholder)
                {
                    requestRemotePath(parentPath, true);
                }
                else
                {
                    navigateTo(parentPath);
                }
                keyEvent->accept();
                return true;
            }
        }
        if (modifiers == Qt::ControlModifier && keyEvent->key() == Qt::Key_C && m_clipboardCopyRequested)
        {
            m_clipboardCopyRequested(selectedFileTransferItems());
            keyEvent->accept();
            return true;
        }
        if (modifiers == Qt::ControlModifier && keyEvent->key() == Qt::Key_V && m_clipboardPasteRequested)
        {
            QString targetDirectory = m_currentPath;
            const int row = m_table->currentRow();
            QTableWidgetItem *nameItem = row < 0 ? nullptr : m_table->item(row, 0);
            if (nameItem != nullptr
                && nameItem->data(Qt::UserRole + 1).toBool()
                && !isParentDirectoryItem(nameItem))
            {
                targetDirectory = nameItem->data(Qt::UserRole).toString();
            }
            m_clipboardPasteRequested(targetDirectory);
            keyEvent->accept();
            return true;
        }
    }
    if (!isDropViewport)
    {
        return QWidget::eventFilter(watched, event);
    }

    if (isTableViewport && event->type() == QEvent::MouseButtonPress)
    {
        auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() == Qt::LeftButton)
        {
            m_dragStartPosition = mouseEvent->pos();
            m_dragStartedForCurrentPress = false;
        }
        return QWidget::eventFilter(watched, event);
    }

    if (isTableViewport && event->type() == QEvent::MouseButtonRelease)
    {
        auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() == Qt::LeftButton)
        {
            m_dragStartedForCurrentPress = false;
            m_dragStartPosition = QPoint();
        }
        return QWidget::eventFilter(watched, event);
    }

    if (isTableViewport && event->type() == QEvent::MouseMove)
    {
        auto *mouseEvent = static_cast<QMouseEvent *>(event);
        const bool leftButtonHeld = (mouseEvent->buttons() & Qt::LeftButton) != 0;
        if (m_dragStartedForCurrentPress && leftButtonHeld)
        {
            // 自定义拖拽返回后仍可能收到本次按压的 MouseMove；阻止 QTableWidget 再启动内置拖拽。
            mouseEvent->accept();
            return true;
        }
        if (leftButtonHeld
            && (mouseEvent->pos() - m_dragStartPosition).manhattanLength() >= QApplication::startDragDistance())
        {
            // DoDragDrop 会运行嵌套事件循环；必须在进入拖拽前锁定本次按压，避免 MouseMove 重入。
            m_dragStartedForCurrentPress = true;
            startDragFromSelection();
            return true;
        }
        return QWidget::eventFilter(watched, event);
    }

    auto dropPosition = [event]() {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        return static_cast<QDragMoveEvent *>(event)->position().toPoint();
#else
        return static_cast<QDragMoveEvent *>(event)->pos();
#endif
    };

    auto dropAction = [this, watched](const QMimeData *mimeData, const QString &targetDirectory) {
        if (m_mode == Mode::RemotePlaceholder && mimeData->hasFormat(RemotePathMimeType))
        {
            return Qt::MoveAction;
        }
        if (m_mode == Mode::Local && mimeData->hasUrls()
            && mimeData->hasFormat(LocalPathMimeType)
            && (watched == m_localTree->viewport() || watched == m_table->viewport()))
        {
            for (const QUrl &url : mimeData->urls())
            {
                if (url.isLocalFile())
                {
                    return isSameLocalVolume(url.toLocalFile(), targetDirectory) ? Qt::MoveAction : Qt::CopyAction;
                }
            }
        }
        return Qt::CopyAction;
    };

    auto requiresTableDirectoryTarget = [this, watched](const QMimeData *mimeData) {
        if (watched != m_table->viewport())
        {
            return false;
        }
        return (m_mode == Mode::Local && mimeData->hasUrls())
            || (m_mode == Mode::RemotePlaceholder && mimeData->hasFormat(RemotePathMimeType));
    };

    auto isTableDirectoryTarget = [this, watched](const QMimeData *mimeData, const QPoint &position) {
        if (watched != m_table->viewport())
        {
            return true;
        }
        const int row = m_mode == Mode::RemotePlaceholder
            ? m_table->indexAt(position).row()
            : m_table->rowAt(position.y());
        QTableWidgetItem *nameItem = row < 0 ? nullptr : m_table->item(row, 0);
        if (isParentDirectoryItem(nameItem))
        {
            return (m_mode == Mode::Local && mimeData->hasFormat(LocalPathMimeType))
                || (m_mode == Mode::RemotePlaceholder && mimeData->hasFormat(RemotePathMimeType));
        }
        return nameItem != nullptr && nameItem->data(Qt::UserRole + 1).toBool();
    };

    if (event->type() == QEvent::DragEnter)
    {
        auto *dragEvent = static_cast<QDragEnterEvent *>(event);
        if (canAcceptTransferDrop(dragEvent->mimeData(), watched))
        {
            const QPoint position = dropPosition();
            const QString targetDirectory = dropTargetDirectory(watched, position);
            dragEvent->setDropAction(dropAction(dragEvent->mimeData(), targetDirectory));
            dragEvent->accept();
            return true;
        }
        QToolTip::hideText();
        return QWidget::eventFilter(watched, event);
    }

    if (event->type() == QEvent::DragMove)
    {
        auto *dragEvent = static_cast<QDragMoveEvent *>(event);
        if (canAcceptTransferDrop(dragEvent->mimeData(), watched))
        {
            const QPoint position = dropPosition();
            const QString targetDirectory = dropTargetDirectory(watched, position);
            if (requiresTableDirectoryTarget(dragEvent->mimeData())
                && !isTableDirectoryTarget(dragEvent->mimeData(), position))
            {
                QToolTip::hideText();
                dragEvent->ignore();
                return true;
            }
            dragEvent->setDropAction(dropAction(dragEvent->mimeData(), targetDirectory));
            dragEvent->accept();
            showTransferDropHint(watched, dragEvent->mimeData(), targetDirectory);
            return true;
        }
        QToolTip::hideText();
        return QWidget::eventFilter(watched, event);
    }

    if (event->type() == QEvent::DragLeave)
    {
        QToolTip::hideText();
        return QWidget::eventFilter(watched, event);
    }

    if (event->type() == QEvent::Drop)
    {
        auto *dropEvent = static_cast<QDropEvent *>(event);
        if (canAcceptTransferDrop(dropEvent->mimeData(), watched))
        {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const QPoint dropPosition = dropEvent->position().toPoint();
#else
            const QPoint dropPosition = dropEvent->pos();
#endif
            const QString targetDirectory = dropTargetDirectory(watched, dropPosition);
            if (requiresTableDirectoryTarget(dropEvent->mimeData())
                && !isTableDirectoryTarget(dropEvent->mimeData(), dropPosition))
            {
                QToolTip::hideText();
                dropEvent->ignore();
                return true;
            }
            handleTransferDrop(dropEvent->mimeData(), dropPosition, watched);
            if (dropEvent->mimeData()->hasFormat(RemotePathMimeType)
                || (m_mode == Mode::Local && dropEvent->mimeData()->hasUrls()
                    && (watched == m_localTree->viewport() || watched == m_table->viewport())))
            {
                dropEvent->setDropAction(dropAction(dropEvent->mimeData(), targetDirectory));
            }
            else
            {
                dropEvent->setDropAction(Qt::CopyAction);
            }
            dropEvent->accept();
            QToolTip::hideText();
            return true;
        }
        QToolTip::hideText();
        return QWidget::eventFilter(watched, event);
    }

    return QWidget::eventFilter(watched, event);
}

/**
 * @brief 按用户点击的表头列切换远程项目排序。
 * @param column 表头列索引。
 */
void FilePanel::sortRemoteItemsByColumn(int column)
{
    if (m_mode != Mode::RemotePlaceholder || m_remoteItems.empty())
    {
        return;
    }

    if (m_remoteSortColumn == column)
    {
        m_remoteSortOrder = m_remoteSortOrder == Qt::AscendingOrder ? Qt::DescendingOrder : Qt::AscendingOrder;
    }
    else
    {
        m_remoteSortColumn = column;
        m_remoteSortOrder = Qt::AscendingOrder;
    }

    populateRemoteItems(m_currentPath, m_remoteItems, m_stateLabel->text());
}

/**
 * @brief 将当前选中文件项目封装为拖拽数据并启动拖拽。
 */
void FilePanel::startDragFromSelection()
{
    const QList<RemoteTransferItem> items = selectedFileTransferItems();
    if (items.isEmpty())
    {
        return;
    }

    if (m_mode == Mode::RemotePlaceholder && m_remoteShellDragRequested)
    {
        m_remoteShellDragRequested(items);
        return;
    }

    auto *mimeData = new QMimeData();
    if (m_mode == Mode::Local)
    {
        QList<QUrl> urls;
        for (const RemoteTransferItem &item : items)
        {
            urls.append(QUrl::fromLocalFile(item.path));
        }
        mimeData->setUrls(urls);
        mimeData->setData(LocalPathMimeType, QByteArrayLiteral("1"));
    }
    else
    {
        mimeData->setData(RemotePathMimeType, panel_shared::encodeRemoteTransferItems(items));
    }

    auto *drag = new QDrag(this);
    drag->setMimeData(mimeData);
    drag->exec(Qt::CopyAction | Qt::MoveAction, Qt::CopyAction);
}

/**
 * @brief 判断当前面板是否可以接收给定拖放数据。
 * @param mimeData 拖放数据。
 * @return 可以接收时返回 true。
 */
bool FilePanel::canAcceptTransferDrop(const QMimeData *mimeData, QObject *watched) const
{
    if (mimeData == nullptr)
    {
        return false;
    }

    const auto hasOnlyLocalUrls = [mimeData]() {
        if (!mimeData->hasUrls())
        {
            return false;
        }
        const QList<QUrl> urls = mimeData->urls();
        if (urls.isEmpty())
        {
            return false;
        }
        return std::all_of(urls.cbegin(), urls.cend(), [](const QUrl &url) {
            return url.isLocalFile();
        });
    };

    if (m_mode == Mode::RemotePlaceholder)
    {
        return (m_localFilesDroppedOnRemote != nullptr
                && hasOnlyLocalUrls())
            || (m_remoteFilesDroppedOnRemote != nullptr
                && mimeData->hasFormat(RemotePathMimeType)
                && !panel_shared::decodeRemoteTransferItems(mimeData->data(RemotePathMimeType)).isEmpty());
    }

    if (m_mode == Mode::Local)
    {
        if (mimeData->hasFormat(RemotePathMimeType))
        {
            return m_remoteFilesDroppedOnLocal != nullptr
                && !panel_shared::decodeRemoteTransferItems(mimeData->data(RemotePathMimeType)).isEmpty();
        }
        return hasOnlyLocalUrls()
            && (watched == m_localTree->viewport() || watched == m_table->viewport());
    }

    return false;
}

/**
 * @brief 根据面板模式处理本地和远程文件拖放。
 * @param mimeData 拖放数据。
 * @param position 投放位置。
 */
void FilePanel::handleTransferDrop(const QMimeData *mimeData, const QPoint &position, QObject *watched)
{
    if (!canAcceptTransferDrop(mimeData, watched))
    {
        return;
    }

    if (m_mode == Mode::RemotePlaceholder)
    {
        if (mimeData->hasFormat(RemotePathMimeType) && m_remoteFilesDroppedOnRemote)
        {
            const QList<RemoteTransferItem> remoteItems = panel_shared::decodeRemoteTransferItems(mimeData->data(RemotePathMimeType));
            if (!remoteItems.isEmpty())
            {
                m_remoteFilesDroppedOnRemote(remoteItems, dropTargetDirectory(watched, position));
            }
            return;
        }

        QStringList localPaths;
        for (const QUrl &url : mimeData->urls())
        {
            if (!url.isLocalFile())
            {
                continue;
            }
            const QString path = url.toLocalFile();
            if (QFileInfo::exists(path))
            {
                localPaths.append(path);
            }
        }
        if (!localPaths.isEmpty())
        {
            m_localFilesDroppedOnRemote(localPaths, dropTargetDirectory(watched, position));
        }
        return;
    }

    if (mimeData->hasUrls()
        && (watched == m_localTree->viewport() || watched == m_table->viewport()))
    {
        QStringList localPaths;
        for (const QUrl &url : mimeData->urls())
        {
            if (url.isLocalFile() && QFileInfo::exists(url.toLocalFile()))
            {
                localPaths.append(QFileInfo(url.toLocalFile()).absoluteFilePath());
            }
        }
        if (!localPaths.isEmpty())
        {
            handleLocalPathDrop(
                localPaths,
                dropTargetDirectory(watched, position),
                mimeData->hasFormat(LocalPathMimeType));
        }
        return;
    }

    const QList<RemoteTransferItem> remoteItems = panel_shared::decodeRemoteTransferItems(mimeData->data(RemotePathMimeType));
    if (!remoteItems.isEmpty())
    {
        m_remoteFilesDroppedOnLocal(remoteItems, dropTargetDirectory(watched, position));
    }
}

/**
 * @brief 计算表格或文件树上的拖放目标目录。
 * @param watched 接收拖放事件的视口。
 * @param position 视口内的拖放位置。
 * @return 目标目录路径。
 */
QString FilePanel::dropTargetDirectory(QObject *watched, const QPoint &position) const
{
    if (m_mode == Mode::RemotePlaceholder)
    {
        if (m_remoteTree != nullptr && watched == m_remoteTree->viewport())
        {
            if (QTreeWidgetItem *item = m_remoteTree->itemAt(position); item != nullptr)
            {
                const QString path = item->data(0, Qt::UserRole).toString();
                if (!path.isEmpty())
                {
                    return path;
                }
            }
            return m_currentPath.isEmpty() ? "/" : m_currentPath;
        }
        return remoteDropTargetDirectory(position);
    }

    if (m_localTree != nullptr && watched == m_localTree->viewport())
    {
        if (QTreeWidgetItem *item = m_localTree->itemAt(position); item != nullptr)
        {
            const QString path = item->data(0, Qt::UserRole).toString();
            if (!path.isEmpty() && QFileInfo(path).isDir())
            {
                return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
            }
        }
    }
    if (m_table != nullptr && watched == m_table->viewport())
    {
        const int row = m_table->rowAt(position.y());
        if (row >= 0)
        {
            QTableWidgetItem *nameItem = m_table->item(row, 0);
            if (nameItem != nullptr && nameItem->data(Qt::UserRole + 1).toBool())
            {
                const QString path = nameItem->data(Qt::UserRole).toString();
                if (!path.isEmpty() && QFileInfo(path).isDir())
                {
                    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
                }
            }
        }
        return QDir::cleanPath(m_currentPath);
    }
    return QDir::cleanPath(m_currentPath);
}

/**
 * @brief 显示当前拖放目标和移动/复制动作提示。
 * @param watched 接收拖放事件的视口。
 * @param mimeData 拖放数据。
 * @param targetDirectory 目标目录。
 */
void FilePanel::showTransferDropHint(QObject *watched, const QMimeData *mimeData, const QString &targetDirectory)
{
    auto *widget = qobject_cast<QWidget *>(watched);
    if (widget == nullptr || targetDirectory.isEmpty())
    {
        QToolTip::hideText();
        return;
    }

    QString actionText;
    if (m_mode == Mode::Local && mimeData->hasUrls()
        && mimeData->hasFormat(LocalPathMimeType)
        && (watched == m_localTree->viewport() || watched == m_table->viewport()))
    {
        for (const QUrl &url : mimeData->urls())
        {
            if (url.isLocalFile())
            {
                actionText = isSameLocalVolume(url.toLocalFile(), targetDirectory) ? "移动到" : "复制到";
                break;
            }
        }
    }
    else if (m_mode == Mode::Local && mimeData->hasUrls()
        && (watched == m_localTree->viewport() || watched == m_table->viewport()))
    {
        actionText = "复制到";
    }
    else if (m_mode == Mode::RemotePlaceholder && mimeData->hasFormat(RemotePathMimeType)
        && (watched == m_remoteTree->viewport() || watched == m_table->viewport()))
    {
        actionText = "移动到";
    }
    else if (m_mode == Mode::RemotePlaceholder && mimeData->hasUrls())
    {
        actionText = "上传到";
    }
    else if (m_mode == Mode::Local && mimeData->hasFormat(RemotePathMimeType))
    {
        actionText = "下载到";
    }

    if (actionText.isEmpty())
    {
        QToolTip::hideText();
        return;
    }
    QToolTip::showText(QCursor::pos(), QString("%1“%2”").arg(actionText, dropTargetDisplayName(targetDirectory)), widget);
}

/**
 * @brief 将本地项目移动或复制到本地文件树目标目录。
 * @param sourcePaths 本地源项目列表。
 * @param targetDirectory 目标目录。
 */
void FilePanel::handleLocalPathDrop(
    const QStringList &sourcePaths,
    const QString &targetDirectory,
    bool internalMove)
{
    if (sourcePaths.isEmpty() || targetDirectory.isEmpty() || !QFileInfo(targetDirectory).isDir())
    {
        return;
    }

    struct LocalDropItem
    {
        QString source;
        QString target;
        bool move = false;
    };
    QList<LocalDropItem> items;
    for (const QString &sourcePath : sourcePaths)
    {
        const QFileInfo sourceInfo(sourcePath);
        if (!sourceInfo.exists())
        {
            showFileOperationWarning(this, "本地拖放失败", QString("源项目不存在：%1").arg(sourcePath));
            return;
        }

        const QString source = sourceInfo.absoluteFilePath();
        if (sameLocalPath(source, targetDirectory) || (sourceInfo.isDir() && isPathInside(targetDirectory, source)))
        {
            showFileOperationWarning(this, "本地拖放失败", "不能将项目拖到自身或其子目录中。");
            return;
        }

        QString target = QDir(targetDirectory).filePath(sourceInfo.fileName());
        if (QFileInfo::exists(target))
        {
            QString newName;
            if (m_dialogsSuppressedForTesting)
            {
                for (int index = 1; index < 10000; ++index)
                {
                    const QString candidate = localConflictRenameCandidate(sourceInfo, index);
                    if (!QFileInfo::exists(QDir(targetDirectory).filePath(candidate)))
                    {
                        newName = candidate;
                        break;
                    }
                }
            }
            else
            {
                while (true)
                {
                    newName = promptConflictRename(
                        this,
                        "本地拖拽重名",
                        target,
                        sourceInfo.fileName(),
                        sourceInfo.isDir());
                    if (newName.isEmpty())
                    {
                        return;
                    }
                    if (!isValidRemoteName(newName))
                    {
                        showInvalidRemoteNameWarning(this);
                        continue;
                    }
                    if (QFileInfo::exists(QDir(targetDirectory).filePath(newName)))
                    {
                        showFileOperationWarning(this, "本地拖拽重名", QString("目标项目仍然存在：%1").arg(newName));
                        continue;
                    }
                    break;
                }
            }
            if (newName.isEmpty())
            {
                return;
            }
            target = QDir(targetDirectory).filePath(newName);
        }
        items.append({source, target, internalMove && isSameLocalVolume(source, targetDirectory)});
    }

    for (const LocalDropItem &item : items)
    {
        bool success = false;
        if (item.move)
        {
            success = QFile::rename(item.source, item.target);
        }
        else
        {
            success = copyLocalPathRecursively(item.source, item.target);
            if (!success)
            {
                removeLocalPathRecursively(item.target);
            }
        }

        if (!success)
        {
            showFileOperationWarning(this, "本地拖放失败", QString("无法将项目处理到：%1").arg(item.target));
            refresh();
            return;
        }
    }
    refresh();
}

/**
 * @brief 收集当前表格选中行对应的传输路径和类型。
 * @return 按行号排序的远程传输项目列表。
 */
QList<RemoteTransferItem> FilePanel::selectedFileTransferItems() const
{
    QList<RemoteTransferItem> items;
    QList<int> rows;
    for (QTableWidgetItem *item : m_table->selectedItems())
    {
        if (!rows.contains(item->row()))
        {
            rows.append(item->row());
        }
    }
    std::sort(rows.begin(), rows.end());

    for (int row : rows)
    {
        QTableWidgetItem *nameItem = m_table->item(row, 0);
        if (nameItem == nullptr)
        {
            continue;
        }

        const QString path = nameItem->data(Qt::UserRole).toString();
        if (path.isEmpty() || isParentDirectoryItem(nameItem))
        {
            continue;
        }

        RemoteTransferItem item;
        item.path = path;
        item.sessionId = m_remoteSessionId;
        item.name = nameItem->text();
        item.size = nameItem->data(Qt::UserRole + 3).toLongLong();
        if (item.size < 0)
        {
            item.size = -1;
        }
        item.isDirectory = nameItem->data(Qt::UserRole + 1).toBool();
        items.append(item);
    }

    return items;
}

/**
 * @brief 计算远程面板拖放目标目录。
 * @param position 投放位置。
 * @return 远程目标目录路径。
 */
QString FilePanel::remoteDropTargetDirectory(const QPoint &position) const
{
    if (m_mode != Mode::RemotePlaceholder)
    {
        return {};
    }

    const int row = m_table->indexAt(position).row();
    if (row < 0)
    {
        return m_currentPath.isEmpty() ? "/" : m_currentPath;
    }

    QTableWidgetItem *nameItem = m_table->item(row, 0);
    if (nameItem == nullptr)
    {
        return m_currentPath.isEmpty() ? "/" : m_currentPath;
    }

    const bool isDirectory = nameItem->data(Qt::UserRole + 1).toBool();
    return isDirectory ? nameItem->data(Qt::UserRole).toString() : m_currentPath;
}

/**
 * @brief 将本地目录内容填充到文件表格。
 * @param path 本地目录路径。
 */
void FilePanel::populateLocalDirectory(const QString &path)
{
    m_table->setSortingEnabled(false);

    const QDir dir(path);
    const QFileInfoList entries = dir.entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot,
        QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);

    QSet<QString> entryPaths;
    for (const QFileInfo &entry : entries)
    {
        entryPaths.insert(normalizedLocalPath(entry.absoluteFilePath()).toCaseFolded());
    }
    for (int row = m_table->rowCount() - 1; row >= 0; --row)
    {
        const QTableWidgetItem *nameItem = m_table->item(row, 0);
        const QString itemPath = nameItem == nullptr
            ? QString()
            : normalizedLocalPath(nameItem->data(Qt::UserRole).toString()).toCaseFolded();
        if (itemPath.isEmpty() || !entryPaths.contains(itemPath))
        {
            m_table->removeRow(row);
        }
    }

    QHash<QString, int> existingRows;
    for (int row = 0; row < m_table->rowCount(); ++row)
    {
        const QTableWidgetItem *nameItem = m_table->item(row, 0);
        if (nameItem != nullptr)
        {
            existingRows.insert(
                normalizedLocalPath(nameItem->data(Qt::UserRole).toString()).toCaseFolded(),
                row);
        }
    }

    for (const QFileInfo &entry : entries)
    {
        const QString pathKey = normalizedLocalPath(entry.absoluteFilePath()).toCaseFolded();
        int row = existingRows.value(pathKey, -1);
        if (row < 0)
        {
            row = m_table->rowCount();
            m_table->insertRow(row);
            existingRows.insert(pathKey, row);
        }

        QTableWidgetItem *nameItem = m_table->item(row, 0);
        if (nameItem == nullptr)
        {
            nameItem = createItem(entry.fileName(), m_iconProvider.icon(entry));
            m_table->setItem(row, 0, nameItem);
        }
        else
        {
            nameItem->setText(entry.fileName());
        }
        nameItem->setData(Qt::UserRole, entry.absoluteFilePath());
        nameItem->setData(Qt::UserRole + 1, entry.isDir());
        nameItem->setData(ItemKindRole, static_cast<int>(ItemKind::Normal));
        nameItem->setToolTip(entry.absoluteFilePath());

        const QStringList values{
            entry.isDir() ? "" : formatFileSize(entry.size()),
            entry.isDir() ? "文件夹" : entry.suffix().isEmpty() ? "文件" : entry.suffix(),
            entry.lastModified().toString("yyyy/MM/dd HH:mm:ss"),
            entry.permission(QFile::WriteUser) ? "可写" : "只读"};
        for (int column = 1; column <= values.size(); ++column)
        {
            QTableWidgetItem *item = m_table->item(row, column);
            if (item == nullptr)
            {
                item = createItem(values.at(column - 1));
                m_table->setItem(row, column, item);
            }
            else
            {
                item->setText(values.at(column - 1));
            }
        }
    }

    if (QDir::cleanPath(dir.absolutePath()).compare(QDir::cleanPath(dir.rootPath()), Qt::CaseInsensitive) != 0)
    {
        QDir parentDir(dir);
        parentDir.cdUp();
        m_table->insertRow(0);
        auto *parentItem = new NavigationItem(style()->standardIcon(QStyle::SP_DirIcon), "..");
        parentItem->setData(Qt::UserRole, QDir::cleanPath(parentDir.absolutePath()));
        parentItem->setData(Qt::UserRole + 1, true);
        parentItem->setData(Qt::UserRole + 3, static_cast<qlonglong>(-1));
        parentItem->setData(ItemKindRole, static_cast<int>(ItemKind::ParentDirectory));
        parentItem->setToolTip("返回上一级目录");
        m_table->setItem(0, 0, parentItem);
        m_table->setItem(0, 1, createItem(""));
        m_table->setItem(0, 2, createItem("上级目录"));
        m_table->setItem(0, 3, createItem(""));
        m_table->setItem(0, 4, createItem(""));
    }

    m_table->setSortingEnabled(true);
    m_stateLabel->setText(QString("%1 个项目").arg(entries.size()));
}

/**
 * @brief 填充远程未连接时的占位表格和目录树。
 */
void FilePanel::populateRemotePlaceholder()
{
    cancelInlineRename();
    m_pendingInlineRenamePath.clear();
    m_pathEdit->setText("/");
    m_pathEdit->setEnabled(false);
    m_refreshButton->setEnabled(false);
    m_backButton->setEnabled(false);
    m_forwardButton->setEnabled(false);
    m_upButton->setEnabled(false);

    m_table->setSortingEnabled(false);
    m_table->setRowCount(0);
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    m_table->setItem(row, 0, createItem("尚未连接远程会话"));
    m_table->setItem(row, 1, createItem(""));
    m_table->setItem(row, 2, createItem("占位"));
    m_table->setItem(row, 3, createItem(""));
    m_table->setItem(row, 4, createItem(""));
    m_stateLabel->setText("远程面板占位，后续接入 FTP/SFTP 会话。");
    updateRemoteTree("/", {});
}

/**
 * @brief 填充远程连接中状态。
 * @param status 用户可见连接状态文本。
 */
void FilePanel::setRemoteConnecting(const QString &status)
{
    if (m_mode != Mode::RemotePlaceholder)
    {
        return;
    }

    cancelInlineRename();
    m_pendingInlineRenamePath.clear();
    m_currentPath.clear();
    m_remoteItems.clear();
    m_pathEdit->setText("/");
    m_pathEdit->setEnabled(false);
    m_refreshButton->setEnabled(false);
    m_backButton->setEnabled(false);
    m_forwardButton->setEnabled(false);
    m_upButton->setEnabled(false);

    m_table->setSortingEnabled(false);
    m_table->setRowCount(0);
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    m_table->setItem(row, 0, createItem("正在连接远程会话"));
    m_table->setItem(row, 1, createItem(""));
    m_table->setItem(row, 2, createItem("连接中"));
    m_table->setItem(row, 3, createItem(""));
    m_table->setItem(row, 4, createItem(""));
    m_stateLabel->setText(status.isEmpty() ? "正在连接远程会话..." : status);
    updateRemoteTree("/", {});
}

/**
 * @brief 显示远程目录后台加载状态，同时保留当前表格内容。
 * @param path 正在请求的远程目录。
 */
void FilePanel::setRemoteLoading(const QString &path)
{
    if (m_mode != Mode::RemotePlaceholder)
    {
        return;
    }

    m_pathEdit->setText(path);
    m_stateLabel->setText(QString("正在加载：%1").arg(path));
}

/**
 * @brief 将远程项目列表填充到文件表格。
 * @param path 当前远程路径。
 * @param items 远程项目列表。
 * @param status 用户可见状态文本。
 */
void FilePanel::populateRemoteItems(const QString &path, const std::vector<FileItem> &items, const QString &status)
{
    m_currentPath = path.isEmpty() ? "/" : path;
    m_remoteItems = items;
    m_pathEdit->setText(m_currentPath);
    m_pathEdit->setEnabled(true);
    m_refreshButton->setEnabled(true);

    m_table->setSortingEnabled(false);
    const std::vector<FileItem> displayItems = sortedRemoteItems(items, m_remoteSortColumn, m_remoteSortOrder);
    QHeaderView *header = m_table->horizontalHeader();
    for (int column = 1; column < m_table->columnCount(); ++column)
    {
        header->setSectionResizeMode(column, QHeaderView::Interactive);
    }

    const bool tableUpdatesEnabled = m_table->updatesEnabled();
    m_table->setUpdatesEnabled(false);
    const QSignalBlocker tableSignals(m_table);
    m_table->clearContents();
    const bool hasParentDirectory = m_currentPath != "/";
    const int firstItemRow = hasParentDirectory ? 1 : 0;
    m_table->setRowCount(static_cast<int>(displayItems.size()) + firstItemRow);
    QHash<QString, QIcon> fileIcons;

    if (hasParentDirectory)
    {
        auto *parentItem = new NavigationItem(style()->standardIcon(QStyle::SP_DirIcon), "..");
        parentItem->setData(Qt::UserRole, remoteParentPath(m_currentPath));
        parentItem->setData(Qt::UserRole + 1, true);
        parentItem->setData(Qt::UserRole + 3, static_cast<qlonglong>(-1));
        parentItem->setData(ItemKindRole, static_cast<int>(ItemKind::ParentDirectory));
        parentItem->setToolTip("返回上一级目录");
        m_table->setItem(0, 0, parentItem);
        m_table->setItem(0, 1, createItem(""));
        m_table->setItem(0, 2, createItem("上级目录"));
        m_table->setItem(0, 3, createItem(""));
        m_table->setItem(0, 4, createItem(""));
    }

    for (int index = 0; index < static_cast<int>(displayItems.size()); ++index)
    {
        const int row = index + firstItemRow;
        const FileItem &entry = displayItems.at(static_cast<std::size_t>(index));
        const bool isDirectory = entry.type == FileItemType::Directory;
        const QString name = QString::fromStdString(entry.name);
        QIcon icon;
        if (entry.type == FileItemType::File)
        {
            const QString iconKey = QFileInfo(name).suffix().toLower();
            const auto cachedIcon = fileIcons.constFind(iconKey);
            if (cachedIcon != fileIcons.constEnd())
            {
                icon = cachedIcon.value();
            }
            else
            {
                icon = iconForFileItem(this, m_iconProvider, name, entry.type);
                fileIcons.insert(iconKey, icon);
            }
        }
        else
        {
            icon = iconForFileItem(this, m_iconProvider, name, entry.type);
        }
        QTableWidgetItem *nameItem = createItem(name, icon);
        nameItem->setData(Qt::UserRole, QString::fromStdString(entry.path));
        nameItem->setData(Qt::UserRole + 1, isDirectory);
        nameItem->setData(ItemKindRole, static_cast<int>(ItemKind::Normal));
        nameItem->setData(Qt::UserRole + 3, static_cast<qlonglong>(entry.size));
        nameItem->setData(FileOwnerRole, QString::fromStdString(entry.owner));
        nameItem->setToolTip(QString::fromStdString(entry.path));

        m_table->setItem(row, 0, nameItem);
        m_table->setItem(row, 1, createItem(isDirectory ? "" : formatFileSize(entry.size)));
        m_table->setItem(row, 2, createItem(fileItemTypeText(entry.type)));
        m_table->setItem(row, 3, createItem(formattedModifiedTime(QString::fromStdString(entry.modifiedTime))));
        m_table->setItem(row, 4, createItem(QString::fromStdString(entry.permissions)));
    }

    m_table->setUpdatesEnabled(tableUpdatesEnabled);
    if (tableUpdatesEnabled)
    {
        m_table->viewport()->update();
    }

    m_table->horizontalHeader()->setSortIndicator(m_remoteSortColumn, m_remoteSortOrder);
    m_stateLabel->setText(status.isEmpty() ? QString("%1 个远程项目").arg(items.size()) : status);
    updateRemoteTree(m_currentPath, items);

    if (!m_pendingInlineRenamePath.isEmpty())
    {
        const QString pendingPath = m_pendingInlineRenamePath;
        for (int row = 0; row < m_table->rowCount(); ++row)
        {
            QTableWidgetItem *nameItem = m_table->item(row, 0);
            if (nameItem != nullptr && nameItem->data(Qt::UserRole).toString() == pendingPath)
            {
                m_pendingInlineRenamePath.clear();
                beginInlineRenameForPath(pendingPath);
                break;
            }
        }
    }
}

/**
 * @brief 按当前路径重建本地目录树并选中当前目录。
 * @param path 当前本地路径。
 */
void FilePanel::updateLocalTreeSelection(const QString &path)
{
    if (m_localTree == nullptr)
    {
        return;
    }

    const QString currentPath = QDir::cleanPath(path);
    m_localTree->clear();

    QTreeWidgetItem *currentItem = nullptr;
    const QFileInfoList drives = QDir::drives();
    const QIcon driveIcon = style()->standardIcon(QStyle::SP_DriveHDIcon);
    const QIcon directoryIcon = style()->standardIcon(QStyle::SP_DirIcon);
    for (const QFileInfo &drive : drives)
    {
        const QString drivePath = QDir::cleanPath(drive.absoluteFilePath());
        auto *driveItem = new QTreeWidgetItem(m_localTree, {QDir::toNativeSeparators(drivePath)});
        driveItem->setIcon(0, driveIcon);
        driveItem->setData(0, Qt::UserRole, drivePath);

        if (!currentPath.startsWith(drivePath, Qt::CaseInsensitive))
        {
            continue;
        }

        currentItem = driveItem;
        const QStringList pathParts = QDir(drivePath).relativeFilePath(currentPath).split('/', Qt::SkipEmptyParts);
        QString parentPath = drivePath;
        for (const QString &part : pathParts)
        {
            const QFileInfoList siblingDirs = QDir(parentPath).entryInfoList(
                QDir::Dirs | QDir::NoDotAndDotDot,
                QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
            QTreeWidgetItem *pathItem = nullptr;
            const QString nextPath = QDir::cleanPath(QDir(parentPath).filePath(part));
            for (const QFileInfo &siblingDir : siblingDirs)
            {
                const QString siblingPath = QDir::cleanPath(siblingDir.absoluteFilePath());
                auto *siblingItem = new QTreeWidgetItem(currentItem, {siblingDir.fileName()});
                siblingItem->setIcon(0, directoryIcon);
                siblingItem->setData(0, Qt::UserRole, siblingPath);
                if (siblingPath.compare(nextPath, Qt::CaseInsensitive) == 0)
                {
                    pathItem = siblingItem;
                }
            }

            currentItem->setExpanded(true);
            if (pathItem == nullptr)
            {
                pathItem = new QTreeWidgetItem(currentItem, {part});
                pathItem->setIcon(0, directoryIcon);
                pathItem->setData(0, Qt::UserRole, nextPath);
            }
            currentItem = pathItem;
            parentPath = nextPath;
        }
    }

    if (currentItem == nullptr)
    {
        return;
    }

    const QDir currentDir(currentPath);
    const QFileInfoList childDirs = currentDir.entryInfoList(
        QDir::Dirs | QDir::NoDotAndDotDot,
        QDir::DirsFirst | QDir::Name | QDir::IgnoreCase);
    for (const QFileInfo &childDir : childDirs)
    {
        auto *childItem = new QTreeWidgetItem(currentItem, {childDir.fileName()});
        childItem->setIcon(0, directoryIcon);
        childItem->setData(0, Qt::UserRole, QDir::cleanPath(childDir.absoluteFilePath()));
    }

    currentItem->setExpanded(true);
    m_localTree->setCurrentItem(currentItem);
    m_localTree->scrollToItem(currentItem, QAbstractItemView::PositionAtCenter);
}

/**
 * @brief 按已知目录和当前目录项目重建远程目录树。
 * @param path 当前远程路径。
 * @param items 当前目录项目列表。
 */
void FilePanel::updateRemoteTree(const QString &path, const std::vector<FileItem> &items)
{
    if (m_remoteTree == nullptr)
    {
        return;
    }

    const QString currentPath = path.isEmpty() ? "/" : path;
    const bool treeUpdatesEnabled = m_remoteTree->updatesEnabled();
    m_remoteTree->setUpdatesEnabled(false);
    const QSignalBlocker treeSignals(m_remoteTree);
    m_remoteTree->clear();

    const QIcon rootIcon = style()->standardIcon(QStyle::SP_DriveNetIcon);
    const QIcon directoryIcon = style()->standardIcon(QStyle::SP_DirIcon);
    auto *root = new QTreeWidgetItem(m_remoteTree, {"/"});
    root->setIcon(0, rootIcon);
    root->setData(0, Qt::UserRole, "/");

    QMap<QString, QTreeWidgetItem *> treeItems;
    treeItems.insert("/", root);

    QStringList directories = m_remoteKnownDirectories;
    directories.append(currentPath);
    for (const FileItem &entry : items)
    {
        if (entry.type == FileItemType::Directory)
        {
            directories.append(QString::fromStdString(entry.path));
        }
    }
    directories.removeDuplicates();
    directories.sort(Qt::CaseInsensitive);

    QTreeWidgetItem *currentItem = root;
    for (QString directoryPath : directories)
    {
        if (directoryPath.isEmpty())
        {
            continue;
        }
        if (!directoryPath.startsWith('/'))
        {
            directoryPath.prepend('/');
        }
        while (directoryPath.size() > 1 && directoryPath.endsWith('/'))
        {
            directoryPath.chop(1);
        }
        if (directoryPath == "/" || treeItems.contains(directoryPath))
        {
            continue;
        }

        const int slashIndex = directoryPath.lastIndexOf('/');
        const QString parentPath = slashIndex <= 0 ? "/" : directoryPath.left(slashIndex);
        QTreeWidgetItem *parentItem = treeItems.value(parentPath, root);
        const QString name = directoryPath.mid(slashIndex + 1);

        auto *child = new QTreeWidgetItem(parentItem, {name});
        child->setIcon(0, directoryIcon);
        child->setData(0, Qt::UserRole, directoryPath);
        treeItems.insert(directoryPath, child);
        parentItem->setExpanded(true);
        if (directoryPath == currentPath)
        {
            currentItem = child;
        }
    }

    currentItem->setExpanded(true);
    m_remoteTree->setCurrentItem(currentItem);
    m_remoteTree->scrollToItem(currentItem, QAbstractItemView::PositionAtCenter);
    m_remoteTree->setUpdatesEnabled(treeUpdatesEnabled);
    if (treeUpdatesEnabled)
    {
        m_remoteTree->viewport()->update();
    }
}

/**
 * @brief 创建带提示文本的文件表格单元格。
 * @param text 单元格显示文本。
 * @param icon 单元格图标。
 * @return 新建的表格项。
 */
QTableWidgetItem *FilePanel::createItem(const QString &text, const QIcon &icon) const
{
    auto *item = new QTableWidgetItem(icon, text);
    item->setToolTip(text);
    return item;
}

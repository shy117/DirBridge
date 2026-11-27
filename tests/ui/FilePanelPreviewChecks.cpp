#include "FilePanelPreviewChecks.h"
#include "ui/FilePanel.h"
#include "ui/panel_shared.h"

#include <QAbstractItemDelegate>
#include <QApplication>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileInfo>
#include <QHeaderView>
#include <QLineEdit>
#include <QMimeData>
#include <QPushButton>
#include <QShortcut>
#include <QTableWidget>
#include <QTabWidget>
#include <QTextStream>
#include <QTreeWidget>
#include <QUrl>

namespace
{
QTableWidgetItem *findName(QTableWidget &table, const QString &name)
{
    for (int row = 0; row < table.rowCount(); ++row)
    {
        QTableWidgetItem *item = table.item(row, 0);
        if (item != nullptr && item->text() == name)
        {
            return item;
        }
    }
    return nullptr;
}

QString visibleType(QTableWidget &table, const QString &name)
{
    const auto *item = findName(table, name);
    const auto *type = item == nullptr ? nullptr : table.item(item->row(), 2);
    return type == nullptr ? QString() : type->text();
}

/**
 * @brief 模拟 F2 后提交内联编辑。一并触发表格委托和文件面板的编辑完成逻辑。
 * @param panel 正在检查的面板。
 * @param table 面板中的文件表格。
 * @param item 要改名的文件项目。
 * @param shortcutName 面板模式对应的重命名快捷键对象名。
 * @param name 要提交的新名称。
 * @return 找到并提交了内联编辑器时返回 true。
 */
bool renameInline(FilePanel &panel, QTableWidget &table, QTableWidgetItem &item,
                  const QString &shortcutName, const QString &name)
{
    auto *shortcut = panel.findChild<QShortcut *>(shortcutName);
    if (shortcut == nullptr)
    {
        return false;
    }
    table.setCurrentItem(&item, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    QMetaObject::invokeMethod(shortcut, "activated", Qt::DirectConnection);
    auto *editor = panel.findChild<QLineEdit *>("inlineRenameEditor");
    if (editor == nullptr)
    {
        return false;
    }
    editor->setText(name);
    QAbstractItemDelegate *delegate = table.itemDelegate();
    delegate->commitData(editor);
    delegate->closeEditor(editor, QAbstractItemDelegate::NoHint);
    QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
    return true;
}

/**
 * @brief 向文件表格投放 MIME 数据，用真实视口坐标检查文件面板的拖放事件。
 * @param table 接收拖放的表格。
 * @param item 指定投放位置的目录项目。
 * @param data 本地 URL 或远程项目列表。
 * @return 拖入和放下事件都被面板接受时返回 true。
 */
bool sendDrop(QTableWidget &table, QTableWidgetItem &item, const QMimeData &data)
{
    table.scrollToItem(&item);
    const QPoint point = table.visualItemRect(&item).center();
    QDragEnterEvent enter(point, Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(table.viewport(), &enter);
    QDropEvent drop(QPointF(point), Qt::CopyAction, &data, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(table.viewport(), &drop);
    return enter.isAccepted() && drop.isAccepted();
}
}

bool checkFilePanelPreview(FilePanel &local, FilePanel &remote)
{
    const auto fail = [](const char *detail) {
        QTextStream(stderr) << detail << '\n';
        return false;
    };
    QApplication::processEvents();
    auto *localTabs = local.window()->findChild<QTabWidget *>("localTabs");
    auto *remoteTabs = remote.window()->findChild<QTabWidget *>("remoteTabs");
    if (localTabs == nullptr || remoteTabs == nullptr || localTabs->widget(0) != &local
        || remoteTabs->widget(0) != &remote || !remoteTabs->tabsClosable()
        || localTabs->tabText(0) != QString("本地：%1").arg(QDir(local.currentPath()).dirName())
        || remoteTabs->tabText(0) != "远程：模拟")
    {
        return fail("Preview is missing the local or remote session tab");
    }
    auto *localTable = local.findChild<QTableWidget *>("localFileTable");
    auto *remoteTable = remote.findChild<QTableWidget *>("remoteFileTable");
    auto *localTree = local.findChild<QTreeWidget *>("localFileTree");
    auto *remoteTree = remote.findChild<QTreeWidget *>("remoteFileTree");
    auto *localPath = local.findChild<QLineEdit *>("localPathEdit");
    auto *remotePath = remote.findChild<QLineEdit *>("remotePathEdit");
    auto *localUp = local.findChild<QPushButton *>("localUpButton");
    auto *remoteBack = remote.findChild<QPushButton *>("remoteBackButton");
    if (localTable == nullptr || remoteTable == nullptr || localTree == nullptr || remoteTree == nullptr
        || localPath == nullptr || remotePath == nullptr || localUp == nullptr || remoteBack == nullptr)
    {
        return fail("File panel form is missing mode-specific controls");
    }
    const QStringList columns{"名称", "大小", "类型", "修改时间", "权限"};
    for (QTableWidget *table : {localTable, remoteTable})
    {
        if (table->columnCount() != columns.size() || !table->verticalHeader()->isHidden()
            || table->dragDropMode() != QAbstractItemView::DragDrop || !table->showDropIndicator())
        {
            return fail("File table layout or drag mode changed");
        }
        for (int column = 0; column < columns.size(); ++column)
        {
            const auto *header = table->horizontalHeaderItem(column);
            if (header == nullptr || header->text() != columns.at(column))
            {
                return fail("File table headers changed");
            }
        }
    }
    if (localUp->icon().isNull() || remoteBack->icon().isNull()
        || !localTree->isHeaderHidden() || !remoteTree->isHeaderHidden()
        || localTree->dragDropMode() != QAbstractItemView::DropOnly
        || remoteTree->dragDropMode() != QAbstractItemView::DropOnly)
    {
        return fail("Navigation icons or directory tree drag settings changed");
    }

    const QString originalLocalPath = local.currentPath();
    const QString originalRemotePath = remote.currentPath();
    localPath->setText(QDir(originalLocalPath).filePath("subfolder"));
    localPath->returnPressed();
    if (!local.currentPath().endsWith("/subfolder") || localTabs->tabText(0) != "本地：subfolder")
    {
        return fail("Local path navigation did not enter the fixture directory");
    }
    localUp->click();
    remotePath->setText(originalRemotePath + "/upload");
    remotePath->returnPressed();
    if (local.currentPath() != originalLocalPath || remote.currentPath() != originalRemotePath + "/upload")
    {
        return fail("Local parent navigation or remote path navigation failed");
    }
    remoteBack->click();
    if (remote.currentPath() != originalRemotePath)
    {
        return fail("Remote back navigation did not restore the original directory");
    }

    remoteTable->horizontalHeader()->sectionClicked(2);
    const auto *manual = findName(*remoteTable, "manual.pdf");
    const auto *readme = findName(*remoteTable, "readme.txt");
    const auto *archive = findName(*remoteTable, "archive.zip");
    if (manual == nullptr || readme == nullptr || archive == nullptr
        || visibleType(*remoteTable, "manual.pdf") != "pdf" || visibleType(*remoteTable, "readme.txt") != "txt"
        || manual->row() >= readme->row() || readme->row() >= archive->row())
    {
        return fail("Remote type sorting does not follow the visible suffixes");
    }

    auto *localFile = findName(*localTable, "local.txt");
    auto *remoteFile = findName(*remoteTable, "readme.txt");
    if (localFile == nullptr || remoteFile == nullptr
        || !renameInline(local, *localTable, *localFile, "localRenameShortcut", "renamed.txt")
        || !renameInline(remote, *remoteTable, *remoteFile, "remoteRenameShortcut", "remote-renamed.txt"))
    {
        return fail("File panel inline rename could not be committed");
    }
    const QString renamedPath = QDir(originalLocalPath).filePath("renamed.txt");
    if (!QFileInfo::exists(renamedPath) || findName(*remoteTable, "remote-renamed.txt") == nullptr)
    {
        return fail("Inline rename did not update the local file or fake remote directory");
    }

    auto *upload = findName(*remoteTable, "upload");
    QMimeData localMime;
    localMime.setUrls({QUrl::fromLocalFile(renamedPath)});
    if (upload == nullptr || !sendDrop(*remoteTable, *upload, localMime))
    {
        return fail("Remote table rejected a local file dropped onto a directory");
    }
    remotePath->setText(originalRemotePath + "/upload");
    remotePath->returnPressed();
    if (findName(*remoteTable, "renamed.txt") == nullptr)
    {
        return fail("Local drop did not reach the selected fake remote directory");
    }

    auto *subfolder = findName(*localTable, "subfolder");
    RemoteTransferItem remoteItem{originalRemotePath + "/remote-renamed.txt", "file-panel-preview", "remote-renamed.txt", 12, false};
    QMimeData remoteMime;
    remoteMime.setData(panel_shared::RemotePathMimeType, panel_shared::encodeRemoteTransferItems({remoteItem}));
    if (subfolder == nullptr || !sendDrop(*localTable, *subfolder, remoteMime)
        || !QFileInfo::exists(QDir(originalLocalPath).filePath("subfolder/remote-renamed.txt")))
    {
        return fail("Remote drop did not reach the selected local directory");
    }
    remoteTabs->tabCloseRequested(0);
    if (remoteTabs->count() != 0 || !remoteTabs->isHidden())
    {
        return fail("Closing the remote preview tab did not hide the remote panel");
    }
    return true;
}

#include "ui/SessionManagerWidget.h"

#include "ui/SiteCatalog.h"
#include "ui/SiteProfileDialog.h"
#include "ui/window_shared.h"
#include "ui_SessionManagerWidget.h"

#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>

#include <algorithm>
#include <exception>
#include <map>
#include <utility>

using namespace window_shared;

SessionManagerWidget::SessionManagerWidget(SiteCatalog &catalog, QWidget *parent)
    : QWidget(parent)
    , m_catalog(catalog)
{
    Ui::sessionManagerWidget ui;
    ui.setupUi(this);
    m_tree = ui.sessionManagerTree;
    connect(m_tree, &QTreeWidget::customContextMenuRequested, this, &SessionManagerWidget::showContextMenu);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int) {
        const auto type = static_cast<SessionTreeItemType>(item->data(0, sessionItemTypeRole).toInt());
        const QString id = item->data(0, siteIdRole).toString();
        if (type == SessionTreeItemType::Site)
        {
            Q_EMIT siteActivated(id);
            Q_EMIT connectRequested(id, {});
        }
        else if (type == SessionTreeItemType::Recent && !item->isDisabled())
        {
            Q_EMIT connectRequested(id, item->data(0, remotePathRole).toString());
        }
    });
    connect(&m_catalog, &SiteCatalog::changed, this, &SessionManagerWidget::refresh);
    refresh();
}

void SessionManagerWidget::setSessions(
    const std::vector<RecentSession> &recent, const QString &currentSiteId, const QString &currentStatus)
{
    m_recent = recent;
    m_currentSiteId = currentSiteId;
    m_currentStatus = currentStatus;
    refresh();
}

void SessionManagerWidget::refresh()
{
    m_tree->clear();
    auto *sitesRoot = new QTreeWidgetItem(m_tree, {"站点"});
    sitesRoot->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::SitesRoot));
    sitesRoot->setExpanded(true);

    std::map<QString, QTreeWidgetItem *> groupItems;
    for (const std::string &storedGroup : m_catalog.groups())
    {
        const QString groupName = QString::fromStdString(storedGroup).trimmed();
        if (groupName.isEmpty() || groupName == QString("未分组"))
        {
            continue;
        }
        if (groupItems.find(groupName.toCaseFolded()) != groupItems.end())
        {
            continue;
        }

        auto *groupItem = new QTreeWidgetItem(sitesRoot, {groupName});
        groupItem->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::Group));
        groupItem->setData(0, groupNameRole, QString::fromStdString(storedGroup));
        groupItem->setExpanded(true);
        groupItems.emplace(groupName.toCaseFolded(), groupItem);
    }

    for (int index = 0; index < static_cast<int>(m_catalog.sites().size()); ++index)
    {
        const SiteProfile &profile = m_catalog.sites().at(index);
        const QString groupName = QString::fromStdString(profile.group).trimmed().isEmpty()
            ? QString("未分组")
            : QString::fromStdString(profile.group).trimmed();
        QTreeWidgetItem *groupItem = nullptr;
        const auto group = groupItems.find(groupName.toCaseFolded());
        if (group == groupItems.end())
        {
            groupItem = new QTreeWidgetItem(sitesRoot, {groupName});
            groupItem->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::Group));
            groupItem->setData(0, groupNameRole, QString::fromStdString(profile.group));
            groupItem->setExpanded(true);
            groupItems[groupName.toCaseFolded()] = groupItem;
        }
        else
        {
            groupItem = group->second;
        }

        QString label = siteDisplayName(profile);
        if (QString::fromStdString(profile.id) == m_currentSiteId)
        {
            label += m_currentStatus;
        }
        auto *item = new QTreeWidgetItem(groupItem, {label});
        item->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::Site));
        item->setData(0, siteIndexRole, index);
        item->setData(0, siteIdRole, QString::fromStdString(profile.id));
        item->setToolTip(0, QString("%1://%2:%3")
            .arg(QString::fromStdString(toString(profile.protocol)))
            .arg(QString::fromStdString(profile.host))
            .arg(profile.port));
    }

    auto *recentRoot = new QTreeWidgetItem(m_tree, {"最近会话"});
    recentRoot->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::RecentRoot));
    recentRoot->setExpanded(true);
    for (const RecentSession &recent : m_recent)
    {
        const SiteProfile *site = m_catalog.find(QString::fromStdString(recent.siteId));
        const QString displayName = QString::fromStdString(recent.displayName.empty() ? recent.siteId : recent.displayName);
        const QString lastPath = QString::fromStdString(recent.lastRemotePath.empty() ? "/" : recent.lastRemotePath);
        auto *item = new QTreeWidgetItem(recentRoot, {QString("%1  %2").arg(displayName, lastPath)});
        item->setData(0, sessionItemTypeRole, static_cast<int>(SessionTreeItemType::Recent));
        item->setData(0, siteIdRole, QString::fromStdString(recent.siteId));
        item->setData(0, remotePathRole, lastPath);
        item->setToolTip(0, QString("上次打开：%1\n路径：%2").arg(QString::fromStdString(recent.lastOpenedAt), lastPath));
        if (site == nullptr)
        {
            item->setDisabled(true);
            item->setText(0, item->text(0) + "（站点已删除）");
        }
        else if (QString::fromStdString(recent.siteId) == m_currentSiteId)
        {
            item->setText(0, item->text(0) + "（当前）");
        }
    }
}

void SessionManagerWidget::showContextMenu(const QPoint &position)
{
    QTreeWidgetItem *item = m_tree->itemAt(position);
    const auto type = item == nullptr ? SessionTreeItemType{}
        : static_cast<SessionTreeItemType>(item->data(0, sessionItemTypeRole).toInt());
    const QString group = type == SessionTreeItemType::Group ? item->data(0, groupNameRole).toString() : QString();
    QMenu menu(m_tree);
    menu.addAction(fluentIcon("folder_add"), "新建站点", this, [this, group]() {
        createSite(group);
    });
    if (item == nullptr || type == SessionTreeItemType::SitesRoot)
    {
        menu.addSeparator();
        menu.addAction(fluentIcon("folder_add"), "新建分组", this, &SessionManagerWidget::createGroup);
    }
    else if (type == SessionTreeItemType::Group)
    {
        menu.addSeparator();
        menu.addAction(fluentIcon("edit"), "重命名分组", this, [this, group]() {
            renameGroup(group);
        });
        menu.addAction(fluentIcon("delete"), "删除分组", this, [this, group]() {
            removeGroup(group);
        });
    }
    else if (type == SessionTreeItemType::Site)
    {
        const QString id = item->data(0, siteIdRole).toString();
        menu.addSeparator();
        menu.addAction(fluentIcon("checkmark_circle"), "连接", this, [this, id]() {
            Q_EMIT connectRequested(id, {});
        });
        const SiteProfile *site = m_catalog.find(id);
        if (site != nullptr && site->protocol == RemoteProtocol::Sftp)
        {
            menu.addAction(fluentIcon("more_horizontal"), "打开 SSH 终端", this, [this, id]() {
                Q_EMIT sshTerminalRequested(id);
            });
        }
        menu.addAction(fluentIcon("edit"), "编辑站点", this, [this, id]() {
            if (SiteProfileDialog::openEdit(m_catalog, id, this))
            {
                Q_EMIT statusMessage("已保存站点配置。");
            }
        });
        menu.addAction(fluentIcon("delete"), "删除站点", this, [this, id]() {
            removeSite(id);
        });
    }
    else if (type == SessionTreeItemType::Recent)
    {
        const QString id = item->data(0, siteIdRole).toString();
        const QString path = item->data(0, remotePathRole).toString();
        menu.addSeparator();
        auto *action = menu.addAction(fluentIcon("checkmark_circle"), "连接", this, [this, id, path]() {
            Q_EMIT connectRequested(id, path);
        });
        action->setEnabled(!item->isDisabled());
        menu.addAction(fluentIcon("delete"), "删除记录", this, [this, id]() {
            Q_EMIT removeRecentRequested(id);
        });
    }
    else if (type == SessionTreeItemType::RecentRoot)
    {
        menu.addSeparator();
        auto *action = menu.addAction(fluentIcon("delete"), "清空最近会话", this, &SessionManagerWidget::clearRecentRequested);
        action->setEnabled(!m_recent.empty());
    }
    menu.exec(m_tree->viewport()->mapToGlobal(position));
}

void SessionManagerWidget::createSite(const QString &group)
{
    SiteProfile draft;
    if (group.trimmed() != "未分组")
    {
        draft.group = group.trimmed().toStdString();
    }
    if (SiteProfileDialog::openNew(m_catalog, this, std::move(draft)))
    {
        Q_EMIT statusMessage("已新建站点。");
    }
}

void SessionManagerWidget::removeSite(const QString &id)
{
    const SiteProfile *site = m_catalog.find(id);
    if (site != nullptr
        && QMessageBox::question(this, "删除站点", QString("确定删除站点“%1”吗？").arg(siteDisplayName(*site))) == QMessageBox::Yes)
    {
        changeCatalog([&]() {
            return m_catalog.removeSite(id);
        });
    }
}

void SessionManagerWidget::createGroup()
{
    bool accepted = false;
    const QString name = QInputDialog::getText(this, "新建分组", "分组名称：", QLineEdit::Normal, {}, &accepted);
    if (accepted)
    {
        changeCatalog([&]() {
            return m_catalog.createGroup(name);
        }, "分组名称为空、保留名称或已存在。");
    }
}

void SessionManagerWidget::renameGroup(const QString &oldGroup)
{
    bool accepted = false;
    const QString label = oldGroup.trimmed().isEmpty() ? QString("未分组") : oldGroup.trimmed();
    const QString name = QInputDialog::getText(this, "重命名分组",
        QString("将分组“%1”重命名为：").arg(label), QLineEdit::Normal, oldGroup, &accepted).trimmed();
    if (!accepted)
    {
        return;
    }
    if (name.isEmpty())
    {
        Q_EMIT statusMessage("分组名称不能为空，请使用删除分组。");
        return;
    }
    changeCatalog([&]() {
        return m_catalog.renameGroup(oldGroup, name);
    }, "分组名称未变化、为保留名称或已存在。");
}

void SessionManagerWidget::removeGroup(const QString &name)
{
    const QString group = name.trimmed();
    if (group.isEmpty() || group == "未分组")
    {
        return;
    }
    const auto &sites = m_catalog.sites();
    const auto count = std::count_if(sites.begin(), sites.end(), [&group](const SiteProfile &site) {
        return QString::fromStdString(site.group).trimmed().compare(group, Qt::CaseInsensitive) == 0;
    });
    const QString message = count == 0
        ? QString("确定删除空分组“%1”吗？").arg(group)
        : QString("分组“%1”包含 %2 个站点，删除后站点将移动到“未分组”，是否继续？").arg(group).arg(count);
    if (QMessageBox::question(this, "删除分组", message) == QMessageBox::Yes)
    {
        changeCatalog([&]() {
            return m_catalog.removeGroup(group);
        });
    }
}

void SessionManagerWidget::changeCatalog(const std::function<bool()> &operation, const QString &invalidMessage)
{
    try
    {
        if (!operation() && !invalidMessage.isEmpty())
        {
            Q_EMIT statusMessage(invalidMessage);
        }
    }
    catch (const std::exception &error)
    {
        QMessageBox::critical(this, "保存站点配置失败", QString::fromUtf8(error.what()));
    }
}

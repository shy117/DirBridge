#ifndef DIRBRIDGE_UI_SESSION_MANAGER_WIDGET_H
#define DIRBRIDGE_UI_SESSION_MANAGER_WIDGET_H

#include "config/UserSettings.h"

#include <QWidget>
#include <functional>

class QTreeWidget;
class SiteCatalog;

class SessionManagerWidget final : public QWidget
{
    Q_OBJECT

public:
    /**
     * @brief 创建会话管理树，并订阅站点配置变更。
     * @param catalog 站点配置目录，其生命周期应覆盖本控件。
     * @param parent 控件的父部件，可为空以独立显示。
     */
    explicit SessionManagerWidget(SiteCatalog &catalog, QWidget *parent = nullptr);

    /**
     * @brief 更新最近会话和当前站点状态，并重新填充会话树。
     * @param recent 由调用方维护的最近会话记录。
     * @param currentSiteId 当前站点 ID，没有活动会话时为空。
     * @param currentStatus 当前站点名称后显示的状态文本。
     */
    void setSessions(const std::vector<RecentSession> &recent, const QString &currentSiteId, const QString &currentStatus);

Q_SIGNALS:
    /**
     * @brief 双击已保存站点时发出，供主窗口填充快速连接栏。
     * @param id 被双击的站点 ID。
     */
    void siteActivated(const QString &id);
    /**
     * @brief 请求调用方连接站点。
     * @param id 要连接的站点 ID。
     * @param path 最近会话的远程路径，空路径表示使用站点默认路径。
     */
    void connectRequested(const QString &id, const QString &path);
    /**
     * @brief 请求调用方打开站点的 SSH 终端。
     * @param id 对应的 SFTP 站点 ID。
     */
    void sshTerminalRequested(const QString &id);
    /**
     * @brief 请求调用方删除某站点的最近会话记录。
     * @param id 最近会话记录引用的站点 ID。
     */
    void removeRecentRequested(const QString &id);
    /**
     * @brief 请求调用方清空最近会话记录。
     */
    void clearRecentRequested();
    /**
     * @brief 将站点管理操作结果或输入提示交给宿主显示。
     * @param message 用户可见的提示文本。
     */
    void statusMessage(const QString &message);

private:
    /**
     * @brief 重建站点分组和最近会话树，并标注当前或已删除的站点。
     */
    void refresh();
    /**
     * @brief 按节点类型显示可用的站点、分组和会话操作。
     * @param position 树视口内的右键点击位置。
     */
    void showContextMenu(const QPoint &position);
    /**
     * @brief 打开新建站点表单，并在指定分组中保存新站点。
     * @param group 预填分组名，空值或未分组表示不加入命名分组。
     */
    void createSite(const QString &group);
    /**
     * @brief 确认后删除指定站点配置。
     * @param id 要删除的站点 ID。
     */
    void removeSite(const QString &id);
    void createGroup();
    /**
     * @brief 获取新分组名称并保存组内站点的分组变更。
     * @param oldGroup 原分组名称，空值表示未分组。
     */
    void renameGroup(const QString &oldGroup);
    /**
     * @brief 确认后删除分组，并把组内站点移到未分组。
     * @param name 待删除的分组名称。
     */
    void removeGroup(const QString &name);
    /**
     * @brief 执行站点配置修改并统一处理输入提示与写入错误。
     * @param operation 配置操作，未发生修改时返回 false。
     * @param invalidMessage 操作未修改配置时显示的提示，可为空。
     */
    void changeCatalog(const std::function<bool()> &operation, const QString &invalidMessage = {});

    SiteCatalog &m_catalog;
    QTreeWidget *m_tree = nullptr;
    std::vector<RecentSession> m_recent;
    QString m_currentSiteId;
    QString m_currentStatus;
};

#endif

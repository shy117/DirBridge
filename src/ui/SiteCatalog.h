#ifndef DIRBRIDGE_UI_SITE_CATALOG_H
#define DIRBRIDGE_UI_SITE_CATALOG_H

#include "config/SiteStore.h"

#include <QByteArray>
#include <QObject>
#include <QString>

class SiteCatalog : public QObject
{
    Q_OBJECT

public:
    /**
     * @brief 创建绑定到指定配置文件的站点目录。
     * @param path 站点配置文件路径，构造时不加载或写入文件。
     */
    explicit SiteCatalog(std::filesystem::path path);

    /**
     * @brief 加载站点、分组及用于检测外部修改的配置快照。
     * @throws std::exception 配置无法读取、解析或在读取期间被修改。
     */
    void load();
    const std::filesystem::path &path() const;
    /**
     * @brief 取得内存中已加载或成功保存的站点列表。
     * @return 站点列表的只读引用，元素引用在重新加载或提交后可能失效。
     */
    const std::vector<SiteProfile> &sites() const;
    /**
     * @brief 取得显式分组及从站点配置推导出的分组。
     * @return 分组列表的只读引用，元素引用在重新加载或提交后可能失效。
     */
    const std::vector<std::string> &groups() const;
    /**
     * @brief 按稳定 ID 查找当前配置中的站点。
     * @param id 站点 ID。
     * @return 对应站点，未找到时为 nullptr。指针在下次加载或提交后可能失效。
     */
    const SiteProfile *find(const QString &id) const;

    /**
     * @brief 为新站点分配 ID 并保存配置。
     * @param profile 待保存的站点信息，原有 ID 会被替换。
     * @return 带新 ID 的已保存站点。
     * @throws std::exception 配置保存失败或已被外部修改。
     */
    SiteProfile createSite(SiteProfile profile);
    /**
     * @brief 按原 ID 保存对已有站点的修改。
     * @param profile 更新后的站点配置，其 ID 必须已存在。
     * @throws std::exception 站点不存在或配置保存失败。
     */
    void updateSite(SiteProfile profile);
    /**
     * @brief 保留传入 ID，新增站点或覆盖相同 ID 的配置。
     * @param profile 要保存的站点配置。
     * @throws std::exception 配置保存失败或已被外部修改。
     */
    void storeSite(SiteProfile profile);
    /**
     * @brief 删除指定站点并在保存成功后通知界面和最近会话管理。
     * @param id 待删除站点的 ID。
     * @return 已删除并保存时为 true，站点不存在时为 false。
     * @throws std::exception 配置保存失败。
     */
    bool removeSite(const QString &id);
    /**
     * @brief 创建并保存一个独立的站点分组，包括空分组。
     * @param name 分组名称，比较时忽略首尾空白及大小写。
     * @return 成功创建时为 true，名称无效或已存在时为 false。
     * @throws std::exception 配置保存失败。
     */
    bool createGroup(const QString &name);
    /**
     * @brief 重命名分组并批量更新组内站点。
     * @param oldName 原分组名称，空字符串表示未分组。
     * @param newName 新分组名称，空字符串表示移到未分组。
     * @return 已保存实际变更时为 true，名称无效、冲突或无变化时为 false。
     * @throws std::exception 配置保存失败。
     */
    bool renameGroup(const QString &oldName, const QString &newName);
    /**
     * @brief 删除指定分组，并将其中的站点移到未分组。
     * @param name 要删除的分组名称。
     * @return 已删除并保存时为 true，分组无效或不存在时为 false。
     * @throws std::exception 配置保存失败。
     */
    bool removeGroup(const QString &name);
    /**
     * @brief 批量保存指定站点的文件树显示偏好。
     * @param ids 需要更新的站点 ID，忽略不存在的站点。
     * @param visible 是否显示该站点的文件树。
     * @throws std::exception 配置保存失败。
     */
    void setFileTreeVisible(const std::vector<std::string> &ids, bool visible);

Q_SIGNALS:
    /**
     * @brief 在配置写入成功且内存快照更新后发出。
     */
    void changed();
    /**
     * @brief 在删除站点并保存成功后发出，供调用方清理关联记录。
     * @param id 已删除站点的 ID。
     */
    void siteRemoved(const QString &id);

private:
    /**
     * @brief 保存完整配置快照，并在写入成功后更新内存和通知界面。
     * @param sites 待提交的站点列表。
     * @param groups 待提交的分组列表。
     * @throws std::exception 配置未加载、被外部修改、正被其他程序写入或保存失败。
     */
    void commit(std::vector<SiteProfile> sites, std::vector<std::string> groups);

    SiteStore m_store;
    std::vector<SiteProfile> m_sites;
    std::vector<std::string> m_groups;
    QByteArray m_configHash;
    bool m_loaded = false;
};

#endif

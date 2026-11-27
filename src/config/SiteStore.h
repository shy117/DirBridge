#ifndef DIRBRIDGE_CONFIG_SITESTORE_H
#define DIRBRIDGE_CONFIG_SITESTORE_H

#include <filesystem>
#include <string>
#include <vector>

#include "config/SiteProfile.h"

class SiteStore
{
public:
    explicit SiteStore(std::filesystem::path path);

    /**
     * @brief 取得完整程序和站点管理预览共用的默认站点配置路径。
     * @return 相对于进程当前工作目录的 config/sites.json。
     */
    static std::filesystem::path defaultPath();
    const std::filesystem::path &path() const;
    std::vector<SiteProfile> load() const;
    std::vector<std::string> loadGroups() const;
    /**
     * @brief 将站点和分组写入同一份配置，完整写入后再替换原文件。
     * @param sites 要保存的站点列表。
     * @param groups 要保存的分组列表，包括没有站点的分组。
     * @throws std::exception 创建、写入或替换配置文件失败。
     */
    void save(const std::vector<SiteProfile> &sites, const std::vector<std::string> &groups = {}) const;
    SiteProfile createDefaultSite() const;

private:
    std::filesystem::path m_path;
};

#endif // DIRBRIDGE_CONFIG_SITESTORE_H

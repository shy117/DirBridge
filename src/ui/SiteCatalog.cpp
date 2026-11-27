#include "ui/SiteCatalog.h"

#include <QCryptographicHash>
#include <QFile>
#include <QLockFile>
#include <QUuid>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace
{
/**
 * @brief 计算配置文件内容的摘要，检测其他程序对共享配置的修改。
 * @param path 站点配置文件路径。
 * @return SHA-256 摘要，文件不存在时返回空数组。
 * @throws std::exception 配置存在但无法读取。
 */
QByteArray configHash(const std::filesystem::path &path)
{
    if (!std::filesystem::exists(path))
    {
        return {};
    }
    QFile file(QString::fromStdString(path.u8string()));
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file))
    {
        throw std::runtime_error("无法读取站点配置。");
    }
    return hash.result();
}

bool sameGroup(const std::string &stored, const QString &name)
{
    return QString::fromStdString(stored).trimmed().compare(name, Qt::CaseInsensitive) == 0;
}

/**
 * @brief 将有效且不重复的名称加入分组列表。
 * @param groups 待更新的分组列表。
 * @param name 已去掉首尾空白的分组名。
 * @return 新分组已加入时为 true。
 */
bool addGroup(std::vector<std::string> &groups, const QString &name)
{
    if (name.isEmpty() || name == "未分组"
        || std::any_of(groups.begin(), groups.end(), [&name](const std::string &group) {
            return sameGroup(group, name);
        }))
    {
        return false;
    }
    groups.push_back(name.toStdString());
    return true;
}
}

SiteCatalog::SiteCatalog(std::filesystem::path path)
    : m_store(std::move(path))
{
}

void SiteCatalog::load()
{
    const QByteArray originalHash = configHash(m_store.path());
    auto sites = m_store.load();
    auto groups = m_store.loadGroups();
    if (originalHash != configHash(m_store.path()))
    {
        throw std::runtime_error("站点配置在读取期间发生了变化，请重新打开程序。");
    }
    for (const SiteProfile &site : sites)
    {
        addGroup(groups, QString::fromStdString(site.group).trimmed());
    }
    m_sites = std::move(sites);
    m_groups = std::move(groups);
    m_configHash = originalHash;
    m_loaded = true;
}

const std::filesystem::path &SiteCatalog::path() const
{
    return m_store.path();
}

const std::vector<SiteProfile> &SiteCatalog::sites() const
{
    return m_sites;
}

const std::vector<std::string> &SiteCatalog::groups() const
{
    return m_groups;
}

const SiteProfile *SiteCatalog::find(const QString &id) const
{
    const std::string key = id.toStdString();
    const auto site = std::find_if(m_sites.begin(), m_sites.end(), [&key](const SiteProfile &profile) {
        return profile.id == key;
    });
    return site == m_sites.end() ? nullptr : &*site;
}

SiteProfile SiteCatalog::createSite(SiteProfile profile)
{
    profile.id = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    storeSite(profile);
    return profile;
}

void SiteCatalog::updateSite(SiteProfile profile)
{
    if (find(QString::fromStdString(profile.id)) == nullptr)
    {
        throw std::runtime_error("站点不存在或已删除。");
    }
    storeSite(std::move(profile));
}

void SiteCatalog::storeSite(SiteProfile profile)
{
    auto sites = m_sites;
    auto groups = m_groups;
    addGroup(groups, QString::fromStdString(profile.group).trimmed());
    const auto existing = std::find_if(sites.begin(), sites.end(), [&profile](const SiteProfile &site) {
        return site.id == profile.id;
    });
    if (existing == sites.end())
    {
        sites.push_back(std::move(profile));
    }
    else
    {
        *existing = std::move(profile);
    }
    commit(std::move(sites), std::move(groups));
}

bool SiteCatalog::removeSite(const QString &id)
{
    auto sites = m_sites;
    const std::string key = id.toStdString();
    const auto removed = std::remove_if(sites.begin(), sites.end(), [&key](const SiteProfile &site) {
        return site.id == key;
    });
    if (removed == sites.end())
    {
        return false;
    }
    sites.erase(removed, sites.end());
    commit(std::move(sites), m_groups);
    Q_EMIT siteRemoved(id);
    return true;
}

bool SiteCatalog::createGroup(const QString &name)
{
    auto groups = m_groups;
    if (!addGroup(groups, name.trimmed()))
    {
        return false;
    }
    commit(m_sites, std::move(groups));
    return true;
}

bool SiteCatalog::renameGroup(const QString &oldName, const QString &newName)
{
    const QString oldGroup = oldName.trimmed();
    const QString newGroup = newName.trimmed();
    if (oldGroup == newGroup || newGroup == "未分组")
    {
        return false;
    }
    auto groups = m_groups;
    const auto old = std::find_if(groups.begin(), groups.end(), [&oldGroup](const std::string &group) {
        return sameGroup(group, oldGroup);
    });
    if (!newGroup.isEmpty()
        && std::any_of(groups.begin(), groups.end(), [&oldGroup, &newGroup](const std::string &group) {
            return sameGroup(group, newGroup) && !sameGroup(group, oldGroup);
        }))
    {
        return false;
    }
    const bool hasGroup = old != groups.end();
    if (hasGroup)
    {
        if (newGroup.isEmpty())
        {
            groups.erase(old);
        }
        else
        {
            *old = newGroup.toStdString();
        }
    }
    auto sites = m_sites;
    bool changedSites = false;
    for (SiteProfile &site : sites)
    {
        if (sameGroup(site.group, oldGroup))
        {
            site.group = newGroup.toStdString();
            changedSites = true;
        }
    }
    if (!hasGroup && !changedSites)
    {
        return false;
    }
    if (!hasGroup)
    {
        addGroup(groups, newGroup);
    }
    commit(std::move(sites), std::move(groups));
    return true;
}

bool SiteCatalog::removeGroup(const QString &name)
{
    const QString group = name.trimmed();
    if (group.isEmpty() || group == "未分组")
    {
        return false;
    }
    return renameGroup(group, {});
}

void SiteCatalog::setFileTreeVisible(const std::vector<std::string> &ids, bool visible)
{
    auto sites = m_sites;
    bool changed = false;
    for (SiteProfile &site : sites)
    {
        if (site.fileTreeVisible != visible && std::find(ids.begin(), ids.end(), site.id) != ids.end())
        {
            site.fileTreeVisible = visible;
            changed = true;
        }
    }
    if (changed)
    {
        commit(std::move(sites), m_groups);
    }
}

void SiteCatalog::commit(std::vector<SiteProfile> sites, std::vector<std::string> groups)
{
    if (!m_loaded)
    {
        throw std::runtime_error("站点配置未成功加载，无法保存。");
    }
    const auto &path = m_store.path();
    if (path.has_parent_path())
    {
        std::filesystem::create_directories(path.parent_path());
    }
    QLockFile lock(QString::fromStdString(path.u8string()) + ".lock");
    if (!lock.tryLock())
    {
        throw std::runtime_error("已有程序在保存站点配置，请稍后重试。");
    }
    if (configHash(path) != m_configHash)
    {
        throw std::runtime_error("站点配置已被其他程序修改，请重新打开程序后再保存。");
    }
    m_store.save(sites, groups);
    m_configHash = configHash(path);
    lock.unlock();
    m_sites = std::move(sites);
    m_groups = std::move(groups);
    Q_EMIT changed();
}

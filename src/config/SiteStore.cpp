#include "config/SiteStore.h"

#include "config/PasswordCrypto.h"

#include <fstream>
#include <random>
#include <stdexcept>

#include <nlohmann/json.hpp>

SiteStore::SiteStore(std::filesystem::path path)
    : m_path(std::move(path))
{
}

std::filesystem::path SiteStore::defaultPath()
{
    return std::filesystem::path("config") / "sites.json";
}

const std::filesystem::path &SiteStore::path() const
{
    return m_path;
}

std::vector<SiteProfile> SiteStore::load() const
{
    if (!std::filesystem::exists(m_path))
    {
        return {};
    }

    std::ifstream input(m_path);
    if (!input)
    {
        throw std::runtime_error("Failed to open site config for reading: " + m_path.string());
    }

    const nlohmann::json document = nlohmann::json::parse(input);
    return document.value("sites", std::vector<SiteProfile>{});
}

std::vector<std::string> SiteStore::loadGroups() const
{
    if (!std::filesystem::exists(m_path))
    {
        return {};
    }

    std::ifstream input(m_path);
    if (!input)
    {
        throw std::runtime_error("Failed to open site config for reading: " + m_path.string());
    }

    const nlohmann::json document = nlohmann::json::parse(input);
    return document.value("groups", std::vector<std::string>{});
}

void SiteStore::save(const std::vector<SiteProfile> &sites, const std::vector<std::string> &groups) const
{
    nlohmann::json document;
    document["version"] = 1;
    document["passwordStorage"] = passwordStorageScheme();
    document["sites"] = sites;
    document["groups"] = groups;

    const auto parent = m_path.has_parent_path() ? m_path.parent_path() : std::filesystem::path(".");
    std::filesystem::create_directories(parent);
    std::random_device random;
    std::filesystem::path directory;
    for (int attempt = 0; attempt < 16; ++attempt)
    {
        auto candidate = parent / (".dirbridge-sites-" + std::to_string(random()));
        if (std::filesystem::create_directory(candidate))
        {
            directory = std::move(candidate);
            break;
        }
    }
    if (directory.empty())
    {
        throw std::runtime_error("Failed to create a temporary site config directory");
    }

    const auto temporary = directory / m_path.filename();
    try
    {
        std::ofstream output(temporary);
        output << document.dump(4);
        output.close();
        if (!output)
        {
            throw std::runtime_error("Failed to write site config: " + m_path.string());
        }

        std::filesystem::rename(temporary, m_path);
    }
    catch (...)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        std::filesystem::remove(directory, ignored);
        throw;
    }
    std::error_code ignored;
    std::filesystem::remove(directory, ignored);
}

SiteProfile SiteStore::createDefaultSite() const
{
    SiteProfile profile;
    profile.id = "example-sftp";
    profile.name = "示例 SFTP 站点";
    profile.group = "";
    profile.protocol = RemoteProtocol::Sftp;
    profile.host = "127.0.0.1";
    profile.port = defaultPortForProtocol(profile.protocol);
    profile.username = "user";
    profile.password = "";
    profile.defaultRemotePath = "/";
    profile.encoding = "UTF-8";
    return profile;
}

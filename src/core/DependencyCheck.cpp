#include "core/DependencyCheck.h"

#include "config/SiteStore.h"
#include "logging/AppLogger.h"

#include <filesystem>
#include <sstream>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

DependencyCheckResult checkDependencies(const std::filesystem::path &siteConfigPath, const std::string &logDirectory)
{
    DependencyCheckResult result;
    result.curl = checkCurlProtocols();

    if (!result.curl.hasFtp || !result.curl.hasSftp)
    {
        result.errors.push_back("libcurl must support both ftp and sftp");
    }

    try
    {
        nlohmann::json settings = {
            {"app", "DirBridge"},
            {"configVersion", 1},
            {"features", {"ftp", "sftp", "logging"}}
        };

        result.serializedSettings = settings.dump();
        const nlohmann::json parsed = nlohmann::json::parse(result.serializedSettings);
        result.jsonReady = parsed.value("app", "") == "DirBridge";
        if (!result.jsonReady)
        {
            result.errors.push_back("nlohmann/json round trip failed");
        }
    }
    catch (const std::exception &error)
    {
        result.errors.push_back(std::string("nlohmann/json error: ") + error.what());
    }

    try
    {
        auto logger = AppLogger::initialize(logDirectory);
        logger->info("DirBridge dependency check: curl={}, json_ready={}", result.curl.version, result.jsonReady);
        logger->flush();
        result.logPath = AppLogger::logFilePath().string();
        result.loggingReady = std::filesystem::exists(AppLogger::logFilePath());
        if (!result.loggingReady)
        {
            result.errors.push_back("spdlog did not create the log file");
        }
    }
    catch (const std::exception &error)
    {
        result.errors.push_back(std::string("spdlog error: ") + error.what());
    }

    try
    {
        SiteStore store(siteConfigPath);
        result.siteConfigPath = store.path().string();
        if (!std::filesystem::exists(store.path()))
        {
            store.save({store.createDefaultSite()});
        }

        store.load();
        store.loadGroups();
        result.siteStoreReady = true;
    }
    catch (const std::exception &error)
    {
        result.errors.push_back(std::string("site config error: ") + error.what());
    }

    return result;
}

std::string formatDependencyCheck(const DependencyCheckResult &result)
{
    std::ostringstream stream;
    stream << formatCurlProtocolCheck(result.curl) << '\n';
    stream << "nlohmann/json: " << (result.jsonReady ? "ready" : "failed") << '\n';
    stream << "spdlog: " << (result.loggingReady ? "ready" : "failed");
    if (!result.logPath.empty())
    {
        stream << " (" << result.logPath << ")";
    }
    stream << '\n';
    stream << "site config: " << (result.siteStoreReady ? "ready" : "failed");
    if (!result.siteConfigPath.empty())
    {
        stream << " (" << result.siteConfigPath << ")";
    }
    stream << '\n';
    stream << "serialized settings: " << result.serializedSettings;

    if (!result.errors.empty())
    {
        stream << '\n' << "errors:";
        for (const std::string &error : result.errors)
        {
            stream << '\n' << "- " << error;
        }
    }

    return stream.str();
}

bool dependenciesReady(const DependencyCheckResult &result)
{
    return result.curl.hasFtp
        && result.curl.hasSftp
        && result.jsonReady
        && result.loggingReady
        && result.siteStoreReady
        && result.errors.empty();
}

#ifndef DIRBRIDGE_CORE_DEPENDENCYCHECK_H
#define DIRBRIDGE_CORE_DEPENDENCYCHECK_H

#include <filesystem>
#include <string>
#include <vector>

#include "core/CurlProtocolCheck.h"

struct DependencyCheckResult
{
    CurlProtocolCheckResult curl;
    bool jsonReady = false;
    bool loggingReady = false;
    bool siteStoreReady = false;
    std::string serializedSettings;
    std::string logPath;
    std::string siteConfigPath;
    std::vector<std::string> errors;
};

/**
 * @brief 检查协议、JSON、日志和站点配置依赖。
 * @param siteConfigPath 站点配置文件路径，仅当文件不存在时创建示例配置。
 * @param logDirectory 日志目录。
 * @return 各项检查结果及失败原因。
 */
DependencyCheckResult checkDependencies(const std::filesystem::path &siteConfigPath, const std::string &logDirectory);
std::string formatDependencyCheck(const DependencyCheckResult &result);
bool dependenciesReady(const DependencyCheckResult &result);

#endif // DIRBRIDGE_CORE_DEPENDENCYCHECK_H

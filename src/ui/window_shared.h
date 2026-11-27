#ifndef DIRBRIDGE_UI_WINDOW_SHARED_H
#define DIRBRIDGE_UI_WINDOW_SHARED_H

#include <cstdint>
#include <string>

#include <QIcon>
#include <QString>
#include <QStringList>

#include "config/SiteProfile.h"
#include "core/TransferJob.h"

class QComboBox;
class QWidget;

namespace window_shared
{
enum class SessionTreeItemType
{
    Group = 1,
    Site = 2,
    Recent = 3,
    SitesRoot = 4,
    RecentRoot = 5
};

inline constexpr int sessionItemTypeRole = Qt::UserRole;
inline constexpr int siteIndexRole = Qt::UserRole + 1;
inline constexpr int siteIdRole = Qt::UserRole + 2;
inline constexpr int remotePathRole = Qt::UserRole + 3;
inline constexpr int groupNameRole = Qt::UserRole + 4;

inline QString protocolText(RemoteProtocol protocol)
{
    return QString::fromStdString(toString(protocol)).toUpper();
}

/**
 * @brief 取得站点列表和会话标签使用的显示名称。
 * @param profile 站点配置。
 * @return 站点名称，无名称时使用协议与主机地址。
 */
inline QString siteDisplayName(const SiteProfile &profile)
{
    const QString name = QString::fromStdString(profile.name);
    return name.trimmed().isEmpty()
        ? QString("%1 %2").arg(protocolText(profile.protocol), QString::fromStdString(profile.host))
        : name;
}

/**
 * @brief 从 Qt 资源加载指定的 Fluent 图标。
 * @param name 资源图标的基础名称，不含尺寸和样式后缀。
 * @return 对应图标。
 */
inline QIcon fluentIcon(const QString &name)
{
    return QIcon(QString(":/icons/fluent/%1_24_regular.svg").arg(name));
}
QString userFacingRemoteError(const QString &detail);
std::string makeSiteId(const SiteProfile &profile);
int findProtocolIndex(QComboBox *combo, RemoteProtocol protocol);
QString joinRemotePath(const QString &directory, const QString &name);
QString remoteBaseName(const QString &path);
bool isSameOrDescendantRemotePath(QString parent, QString candidate);
std::string makeTransferJobId(const QString &prefix);
std::int64_t currentEpochMillis();
QString transferDirectionText(TransferDirection direction);
QString transferStatusText(TransferStatus status);
QString transferSizeText(std::int64_t bytes);
QString transferSpeedText(double bytesPerSecond);
QString transferDurationText(std::int64_t milliseconds);
QString transferRemainingText(const TransferJob &job);
QString transferElapsedText(const TransferJob &job);
QString transferSizeProgressText(const TransferJob &job);
QString transferMessageText(const TransferJob &job);
QStringList ancestorRemoteDirectories(QString path);
/**
 * @brief 整理表单中的远程路径，补齐缺失的起始斜杠。
 * @param path 用户输入的远程路径。
 * @return 去掉首尾空白的绝对路径文本，空输入返回根路径。
 */
inline QString normalizedRemotePath(QString path)
{
    path = path.trimmed();
    if (!path.startsWith('/'))
    {
        path.prepend('/');
    }
    return path;
}
} // namespace window_shared

#endif // DIRBRIDGE_UI_WINDOW_SHARED_H

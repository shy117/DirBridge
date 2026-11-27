#include "ui/SiteProfileDialog.h"

#include "ui/SiteCatalog.h"
#include "ui/window_shared.h"
#include "ui_SiteProfileDialog.h"

#include <QMessageBox>
#include <QPushButton>

#include <exception>
#include <utility>

bool SiteProfileDialog::openNew(SiteCatalog &catalog, QWidget *parent, SiteProfile draft)
{
    SiteProfileDialog dialog(catalog, std::move(draft), true, parent);
    return dialog.exec() == QDialog::Accepted;
}

bool SiteProfileDialog::openEdit(SiteCatalog &catalog, const QString &id, QWidget *parent)
{
    const SiteProfile *profile = catalog.find(id);
    if (profile == nullptr)
    {
        QMessageBox::warning(parent, "无法编辑站点", "站点不存在或已删除。");
        return false;
    }
    SiteProfileDialog dialog(catalog, *profile, false, parent);
    return dialog.exec() == QDialog::Accepted;
}

SiteProfileDialog::SiteProfileDialog(SiteCatalog &catalog, SiteProfile profile, bool creating, QWidget *parent)
    : QDialog(parent)
    , m_catalog(catalog)
    , m_profile(std::move(profile))
    , m_creating(creating)
    , m_ui(std::make_unique<Ui::siteProfileDialog>())
{
    m_ui->setupUi(this);
    setWindowTitle(creating ? "新建站点" : "编辑站点");
    m_ui->siteNameEdit->setText(QString::fromStdString(m_profile.name));
    m_ui->siteGroupEdit->setText(QString::fromStdString(m_profile.group));
    const QString protocol = window_shared::protocolText(m_profile.protocol);
    if (m_ui->siteProtocolCombo->findText(protocol) < 0)
    {
        m_ui->siteProtocolCombo->addItem(protocol);
    }
    m_ui->siteProtocolCombo->setCurrentText(protocol);
    m_ui->siteHostEdit->setText(QString::fromStdString(m_profile.host));
    const auto port = m_profile.port == 0 ? defaultPortForProtocol(m_profile.protocol) : m_profile.port;
    m_ui->sitePortEdit->setText(QString::number(port));
    m_ui->siteUserEdit->setText(QString::fromStdString(m_profile.username));
    m_ui->sitePasswordEdit->setText(QString::fromStdString(m_profile.password));
    m_ui->siteRemotePathEdit->setText(window_shared::normalizedRemotePath(QString::fromStdString(m_profile.defaultRemotePath)));
    m_ui->siteEncodingEdit->setText(QString::fromStdString(m_profile.encoding.empty() ? "UTF-8" : m_profile.encoding));
    m_ui->siteSshRsaCompatibilityCheck->setChecked(m_profile.sshRsaHostKeyCompatibility);
    m_ui->siteSshRsaCompatibilityCheck->setEnabled(m_profile.protocol == RemoteProtocol::Sftp);
    m_ui->siteButtonBox->button(QDialogButtonBox::Save)->setText("保存");
    m_ui->siteButtonBox->button(QDialogButtonBox::Cancel)->setText("取消");

    connect(m_ui->siteProtocolCombo, &QComboBox::currentTextChanged, this, [this](const QString &text) {
        const RemoteProtocol selected = remoteProtocolFromString(text.toStdString());
        bool ok = false;
        const int port = m_ui->sitePortEdit->text().toInt(&ok);
        if (!ok || port <= 0)
        {
            m_ui->sitePortEdit->setText(QString::number(defaultPortForProtocol(selected)));
        }
        m_ui->siteSshRsaCompatibilityCheck->setEnabled(selected == RemoteProtocol::Sftp);
    });
    connect(m_ui->siteButtonBox, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_ui->siteButtonBox, &QDialogButtonBox::accepted, this, &SiteProfileDialog::accept);
    adjustSize();
}

SiteProfileDialog::~SiteProfileDialog() = default;

void SiteProfileDialog::accept()
{
    SiteProfile profile = m_profile;
    profile.host = m_ui->siteHostEdit->text().trimmed().toStdString();
    if (profile.host.empty())
    {
        QMessageBox::warning(this, "站点信息不完整", "请输入主机地址。");
        m_ui->siteHostEdit->setFocus();
        return;
    }

    profile.name = m_ui->siteNameEdit->text().trimmed().toStdString();
    profile.group = m_ui->siteGroupEdit->text().trimmed().toStdString();
    profile.protocol = remoteProtocolFromString(m_ui->siteProtocolCombo->currentText().toStdString());
    profile.port = m_ui->sitePortEdit->text().toUShort();
    if (profile.port == 0)
    {
        profile.port = defaultPortForProtocol(profile.protocol);
    }
    profile.username = m_ui->siteUserEdit->text().trimmed().toStdString();
    profile.password = m_ui->sitePasswordEdit->text().toStdString();
    profile.defaultRemotePath = window_shared::normalizedRemotePath(m_ui->siteRemotePathEdit->text()).toStdString();
    const QString encoding = m_ui->siteEncodingEdit->text().trimmed();
    profile.encoding = encoding.isEmpty() ? "UTF-8" : encoding.toStdString();
    profile.sshRsaHostKeyCompatibility = profile.protocol == RemoteProtocol::Sftp
        && m_ui->siteSshRsaCompatibilityCheck->isChecked();
    if (profile.name.empty())
    {
        profile.name = window_shared::protocolText(profile.protocol).toStdString() + " " + profile.host;
    }

    try
    {
        if (m_creating)
        {
            m_catalog.createSite(std::move(profile));
        }
        else
        {
            m_catalog.updateSite(std::move(profile));
        }
    }
    catch (const std::exception &error)
    {
        QMessageBox::critical(this, "保存站点配置失败", QString::fromUtf8(error.what()));
        return;
    }
    QDialog::accept();
}

#ifndef DIRBRIDGE_UI_SITE_PROFILE_DIALOG_H
#define DIRBRIDGE_UI_SITE_PROFILE_DIALOG_H

#include "config/SiteProfile.h"

#include <QDialog>
#include <memory>

class SiteCatalog;
namespace Ui
{
class siteProfileDialog;
}

class SiteProfileDialog final : public QDialog
{
public:
    /**
     * @brief 打开新建站点对话框，点击保存时分配新 ID 并写入配置。
     * @param catalog 负责写入配置及发布变更的站点目录。
     * @param parent 对话框的父窗口，传空指针时独立打开。
     * @param draft 用来预填字段的站点草稿。
     * @return 保存成功后为 true，取消或关闭时为 false。
     */
    static bool openNew(SiteCatalog &catalog, QWidget *parent = nullptr, SiteProfile draft = {});
    /**
     * @brief 按站点 ID 打开编辑对话框并保存到原站点。
     * @param catalog 负责读取和保存站点配置的站点目录。
     * @param id 待编辑站点的 ID。
     * @param parent 对话框的父窗口，传空指针时独立打开。
     * @return 保存成功后为 true，站点不存在、取消或关闭时为 false。
     */
    static bool openEdit(SiteCatalog &catalog, const QString &id, QWidget *parent = nullptr);

    ~SiteProfileDialog() override;

    /**
     * @brief 校验表单并保存站点，保存成功后才关闭对话框。
     * @details 校验或写入失败时保留输入，允许继续修改或取消。
     */
    void accept() override;

private:
    /**
     * @brief 用站点配置填充表单并绑定协议切换、保存与取消操作。
     * @param catalog 保存时使用的站点目录。
     * @param profile 表单初始数据及需保留的站点字段。
     * @param creating 是否保存为新站点。
     * @param parent 对话框的父窗口，可为空。
     */
    SiteProfileDialog(SiteCatalog &catalog, SiteProfile profile, bool creating, QWidget *parent);

    SiteCatalog &m_catalog;
    SiteProfile m_profile;
    bool m_creating;
    std::unique_ptr<Ui::siteProfileDialog> m_ui;
};

#endif

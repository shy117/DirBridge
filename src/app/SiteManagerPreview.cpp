#include "ui/SessionManagerWidget.h"
#include "ui/SiteCatalog.h"
#include "ui/SiteProfileDialog.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QFile>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimer>
#include <QTreeWidget>

#include <exception>
#include <filesystem>
#include <stdexcept>

namespace
{
SiteProfile sampleSite()
{
    SiteProfile site;
    site.name = "示例站点";
    site.group = "预览分组";
    site.host = "example.test";
    site.username = "demo";
    return site;
}

/**
 * @brief 将 Qt 路径转换为保留 Unicode 字符的文件系统路径。
 * @param path Qt 提供的本地路径。
 * @return C++ 文件系统路径。
 */
std::filesystem::path localPath(const QString &path)
{
    return std::filesystem::u8path(path.toStdString());
}

/**
 * @brief 在模态站点对话框打开后执行测试操作。
 * @tparam Operation 接收 QDialog 引用的可调用类型。
 * @param operation 要在对话框上执行的操作。
 */
template<typename Operation>
void withSiteDialog(Operation operation)
{
    QTimer::singleShot(0, [operation]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (dialog != nullptr && dialog->objectName() == "siteProfileDialog")
        {
            operation(*dialog);
        }
        else if (dialog != nullptr)
        {
            dialog->reject();
        }
    });
}

/**
 * @brief 在测试中填入站点名称并点击保存。
 * @param dialog 已打开的站点对话框。
 * @param name 写入名称字段的内容。
 * @return 找到预期控件并点击保存时为 true。
 */
bool editNameAndSave(QDialog &dialog, const QString &name)
{
    auto *edit = dialog.findChild<QLineEdit *>("siteNameEdit");
    auto *buttons = dialog.findChild<QDialogButtonBox *>("siteButtonBox");
    auto *save = buttons == nullptr ? nullptr : buttons->button(QDialogButtonBox::Save);
    if (edit == nullptr || save == nullptr || save->text() != "保存")
    {
        dialog.reject();
        return false;
    }
    edit->setText(name);
    save->click();
    return true;
}

/**
 * @brief 在隔离目录中检查站点保存、重载、配置冲突和会话树交互。
 * @param temporary 自动检查专用的临时目录。
 * @return 所有检查通过时为 true。
 */
bool runCheck(const QTemporaryDir &temporary)
{
    const auto path = localPath(temporary.filePath("sites.json"));
    SiteCatalog catalog(path);
    catalog.load();
    SessionManagerWidget manager(catalog);
    auto *tree = manager.findChild<QTreeWidget *>("sessionManagerTree");
    if (tree == nullptr)
    {
        return false;
    }

    withSiteDialog([](QDialog &dialog) {
        editNameAndSave(dialog, "新站点");
    });
    if (!SiteProfileDialog::openNew(catalog, &manager, sampleSite()) || catalog.sites().size() != 1)
    {
        return false;
    }
    withSiteDialog([](QDialog &dialog) {
        editNameAndSave(dialog, "同地址站点");
    });
    if (!SiteProfileDialog::openNew(catalog, &manager, sampleSite()) || catalog.sites().size() != 2
        || catalog.sites().front().id == catalog.sites().back().id)
    {
        return false;
    }
    const QString id = QString::fromStdString(catalog.sites().front().id);
    withSiteDialog([](QDialog &dialog) {
        editNameAndSave(dialog, "已编辑站点");
    });
    if (!SiteProfileDialog::openEdit(catalog, id, &manager))
    {
        return false;
    }
    withSiteDialog([](QDialog &dialog) {
        auto *edit = dialog.findChild<QLineEdit *>("siteNameEdit");
        if (edit != nullptr)
        {
            edit->setText("取消后的名称");
        }
        dialog.reject();
    });
    if (SiteProfileDialog::openEdit(catalog, id, &manager) || !catalog.renameGroup("预览分组", "新分组"))
    {
        return false;
    }

    SiteCatalog reloaded(path);
    reloaded.load();
    const SiteProfile *saved = reloaded.find(id);
    if (saved == nullptr || saved->name != "已编辑站点" || saved->group != "新分组" || reloaded.sites().size() != 2)
    {
        return false;
    }
    const auto rows = tree->findItems("已编辑站点", Qt::MatchExactly | Qt::MatchRecursive);
    if (rows.size() != 1)
    {
        return false;
    }
    QString requestedId;
    QString requestedPath;
    QObject::connect(&manager, &SessionManagerWidget::connectRequested, &manager,
        [&](const QString &siteId, const QString &path) {
            requestedId = siteId;
            requestedPath = path;
        });
    tree->itemDoubleClicked(rows.front(), 0);
    if (requestedId != id || !requestedPath.isEmpty())
    {
        return false;
    }

    RecentSession recent;
    recent.siteId = saved->id;
    recent.displayName = saved->name;
    recent.lastRemotePath = "/data";
    manager.setSessions({recent}, {}, {});
    auto *recentRoot = tree->topLevelItem(1);
    if (recentRoot == nullptr || recentRoot->childCount() != 1)
    {
        return false;
    }
    requestedId.clear();
    tree->itemDoubleClicked(recentRoot->child(0), 0);
    if (requestedId != id || requestedPath != "/data")
    {
        return false;
    }

    if (!catalog.createGroup("新保存的分组"))
    {
        return false;
    }
    try
    {
        reloaded.createGroup("过期的修改");
        return false;
    }
    catch (const std::runtime_error &)
    {
        SiteCatalog latest(path);
        latest.load();
        if (latest.groups() != catalog.groups())
        {
            return false;
        }
    }

    SiteCatalog blocked(localPath(temporary.filePath("blocked/sites.json")));
    blocked.load();
    QFile file(temporary.filePath("blocked"));
    if (!file.open(QIODevice::WriteOnly))
    {
        return false;
    }
    file.close();
    bool failureShown = false;
    bool inputRetained = false;
    withSiteDialog([&](QDialog &dialog) {
        QTimer::singleShot(0, &dialog, [&]() {
            auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (message != nullptr)
            {
                failureShown = message->windowTitle() == "保存站点配置失败";
                message->accept();
            }
        });
        if (editNameAndSave(dialog, "保存失败时保留"))
        {
            auto *edit = dialog.findChild<QLineEdit *>("siteNameEdit");
            inputRetained = dialog.isVisible() && edit != nullptr && edit->text() == "保存失败时保留";
        }
        dialog.reject();
    });
    const bool accepted = SiteProfileDialog::openNew(blocked, &manager, sampleSite());
    return !accepted && failureShown && inputRetained && blocked.sites().empty();
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("DirBridgeSiteManagerPreview");

    try
    {
        if (app.arguments().contains("--check"))
        {
            QTemporaryDir temporary;
            if (!temporary.isValid())
            {
                throw std::runtime_error("Unable to create a temporary site configuration directory");
            }
            const bool ok = runCheck(temporary);
            QTextStream(stderr) << (ok ? "Site manager check passed\n" : "Site manager check failed\n");
            return ok ? 0 : 1;
        }

        SiteCatalog catalog(SiteStore::defaultPath());
        catalog.load();
        if (app.arguments().contains("--new"))
        {
            SiteProfileDialog::openNew(catalog);
            return 0;
        }
        if (app.arguments().contains("--edit"))
        {
            if (catalog.sites().empty())
            {
                QMessageBox::information(nullptr, "编辑站点", "暂无可编辑的站点，请先新建一个。");
                return 0;
            }
            SiteProfileDialog::openEdit(catalog, QString::fromStdString(catalog.sites().front().id));
            return 0;
        }

        QMainWindow window;
        window.setWindowTitle("Session Manager");
        window.resize(360, 500);
        auto *manager = new SessionManagerWidget(catalog, &window);
        window.setCentralWidget(manager);
        QObject::connect(manager, &SessionManagerWidget::statusMessage, &window, [&window](const QString &message) {
            window.statusBar()->showMessage(message);
        });
        QObject::connect(manager, &SessionManagerWidget::connectRequested, &window, [&window](const QString &id, const QString &path) {
            window.statusBar()->showMessage(QString("连接请求：%1 %2").arg(id, path));
        });
        QObject::connect(manager, &SessionManagerWidget::sshTerminalRequested, &window, [&window](const QString &id) {
            window.statusBar()->showMessage(QString("SSH 终端请求：%1").arg(id));
        });
        window.show();
        return app.exec();
    }
    catch (const std::exception &error)
    {
        QTextStream(stderr) << error.what() << '\n';
        return 1;
    }
}

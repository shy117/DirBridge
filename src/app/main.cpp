#include <QAction>
#include <QApplication>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QIcon>
#include <QImage>
#include <QMessageBox>
#include <QPushButton>
#include <QTextStream>
#include <QTemporaryDir>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QTreeWidget>

#include "AppVersion.h"
#include "UiSmokeTests.h"
#include "config/SiteStore.h"
#include "core/CurlProtocolCheck.h"
#include "core/DependencyCheck.h"
#include "logging/AppLogger.h"
#include "ui/MainWindow.h"
#include "ui/TerminalWidget.h"

namespace
{
/**
 * @brief 启动使用实际主窗口及隔离数据的样式预览。
 * @param app 应用对象，用于运行预览事件循环。
 * @param smokeTest 是否自动切换样式、检查组件并退出。
 * @return 预览退出码，准备或检查失败时为非零。
 */
int runUiPreview(QApplication &app, bool smokeTest)
{
    const auto fail = [smokeTest](const QString &message) {
        if (smokeTest)
        {
            QTextStream(stderr) << message << Qt::endl;
        }
        else
        {
            QMessageBox::critical(nullptr, "无法启动样式预览", message);
        }
        return 11;
    };
    QTemporaryDir workspace;
    if (!workspace.isValid() || !QDir(workspace.path()).mkdir("示例文件夹"))
    {
        return fail("无法创建样式预览所需的临时目录。");
    }
    QFile sample(workspace.filePath("设计说明.txt"));
    if (!sample.open(QIODevice::WriteOnly) || sample.write("DirBridge UI preview\n") < 0)
    {
        return fail("无法创建样式预览所需的示例文件。");
    }
    sample.close();

    MainWindow window({}, nullptr, workspace.path());
    window.show();
    bool passed = !smokeTest;
    if (smokeTest)
    {
        QTimer::singleShot(1200, &window, [&]() {
            auto *light = window.findChild<QAction *>("styleLightAction");
            auto *dark = window.findChild<QAction *>("styleDarkAction");
            auto *system = window.findChild<QAction *>("styleSystemAction");
            auto *remote = window.findChild<QTableWidget *>("remoteFileTable");
            auto *refresh = window.findChild<QPushButton *>("localRefreshButton");
            auto *tabs = window.findChild<QTabWidget *>("bottomTabs");
            auto *terminalHost = window.findChild<QWidget *>("terminalHost");
            auto *terminal = window.findChild<TerminalWidget *>();
            if (light != nullptr && dark != nullptr && system != nullptr && remote != nullptr
                && refresh != nullptr && tabs != nullptr && terminalHost != nullptr && terminal != nullptr
                && remote->rowCount() > 0 && window.findChild<QTableWidget *>("localFileTable") != nullptr
                && window.findChild<QTreeWidget *>("sessionManagerTree") != nullptr
                && window.findChild<QTreeWidget *>("transferTable") != nullptr)
            {
                tabs->setCurrentWidget(terminalHost);
                auto snapshot = std::make_shared<dirbridge::terminal::TerminalSnapshot>();
                snapshot->defaultBackground = {21, 22, 23, true};
                terminal->setSnapshot(snapshot);
                const auto terminalBackground = [terminal]() {
                    const QImage sample = terminal->grab().toImage();
                    return sample.isNull()
                        ? QColor() : sample.pixelColor(sample.width() / 2, sample.height() / 2);
                };
                const auto iconGray = [refresh](QIcon::Mode mode) {
                    const QImage image = refresh->icon().pixmap(24, 24, mode).toImage();
                    int gray = -1;
                    int alpha = 0;
                    for (int y = 0; y < image.height(); ++y)
                    {
                        for (int x = 0; x < image.width(); ++x)
                        {
                            const QColor color = image.pixelColor(x, y);
                            if (color.alpha() > alpha)
                            {
                                alpha = color.alpha();
                                gray = qGray(color.rgb());
                            }
                        }
                    }
                    return gray;
                };
                light->trigger();
                const int lightIcon = iconGray(QIcon::Normal);
                const bool lightApplied = light->isChecked() && app.styleSheet().contains("#f4f6fa")
                    && terminalBackground() == QColor("#ffffff") && lightIcon >= 0 && lightIcon < 120;
                dark->trigger();
                const bool darkApplied = dark->isChecked() && app.styleSheet().contains("#0b0b0c")
                    && terminalBackground() == QColor("#1e1e1e") && iconGray(QIcon::Normal) > 180
                    && iconGray(QIcon::Disabled) > 130;
                system->trigger();
                passed = lightApplied && darkApplied && system->isChecked() && app.styleSheet().isEmpty()
                    && terminalBackground() == QColor(21, 22, 23) && iconGray(QIcon::Normal) == lightIcon;
            }
            QTextStream(stderr) << (passed ? "主窗口样式预览检查通过。" : "主窗口样式预览检查失败。") << Qt::endl;
            window.close();
        });
    }
    const int result = app.exec();
    return passed ? result : 11;
}
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    app.setWindowIcon(QIcon(":/icons/app/dirbridge.ico"));
    QApplication::setApplicationName("DirBridge");
    QApplication::setApplicationVersion(DIRBRIDGE_APP_VERSION);

    QCommandLineParser parser;
    parser.setApplicationDescription("DirBridge remote folder manager");
    parser.addHelpOption();
    parser.addVersionOption();

    QCommandLineOption checkCurlOption("check-curl", "Check libcurl protocol support and exit.");
    QCommandLineOption checkDepsOption("check-deps", "Check libcurl, JSON and logging support and exit.");
    QCommandLineOption smokeTestOption("smoke-test", "Show the main window briefly and exit.");
    QCommandLineOption uiPreviewOption("ui-preview", "使用示例数据打开独立的主窗口样式预览。");
    QCommandLineOption uiRemoteSmokeTestOption("ui-remote-smoke-test", "Check remote UI object wiring and exit.");
    QCommandLineOption uiRemoteWorkflowSmokeTestOption("ui-remote-workflow-smoke-test", "Check remote UI state workflow with fake backend and exit.");
    QCommandLineOption uiClipboardDragSmokeTestOption("ui-clipboard-drag-smoke-test", "Check clipboard and Explorer drag/drop workflows with fake backend and exit.");
    QCommandLineOption uiRemoteLiveSmokeTestOption("ui-remote-live-smoke-test", "Check remote UI state workflow with a real FTP/SFTP server and exit.");
    QCommandLineOption uiSavedSiteSmokeTestOption("ui-saved-site-smoke-test", "Check a saved site connection without exposing its password.", "site-name");
    QCommandLineOption uiRemoteLiveRefreshSmokeTestOption("ui-remote-live-refresh-smoke-test", "Check remote UI refresh with a real FTP/SFTP server and exit.");
    QCommandLineOption uiRemoteLiveTransferSmokeTestOption("ui-remote-live-transfer-smoke-test", "Check upload/download transfer UI workflow with a real FTP/SFTP server and exit.");
    parser.addOption(checkCurlOption);
    parser.addOption(checkDepsOption);
    parser.addOption(smokeTestOption);
    parser.addOption(uiPreviewOption);
    parser.addOption(uiRemoteSmokeTestOption);
    parser.addOption(uiRemoteWorkflowSmokeTestOption);
    parser.addOption(uiClipboardDragSmokeTestOption);
    parser.addOption(uiRemoteLiveSmokeTestOption);
    parser.addOption(uiSavedSiteSmokeTestOption);
    parser.addOption(uiRemoteLiveRefreshSmokeTestOption);
    parser.addOption(uiRemoteLiveTransferSmokeTestOption);
    parser.process(app);

    if (parser.isSet(uiPreviewOption))
    {
        return runUiPreview(app, parser.isSet(smokeTestOption));
    }

    const CurlProtocolCheckResult curlCheck = checkCurlProtocols();

    if (!curlCheck.hasFtp || !curlCheck.hasSftp)
    {
        QTextStream(stdout) << QString::fromStdString(formatCurlProtocolCheck(curlCheck)) << Qt::endl;
        QTextStream(stderr) << "The linked libcurl build must support both ftp and sftp." << Qt::endl;
        return 2;
    }

    if (parser.isSet(checkCurlOption))
    {
        QTextStream(stdout) << QString::fromStdString(formatCurlProtocolCheck(curlCheck)) << Qt::endl;
        return 0;
    }

    const DependencyCheckResult dependencyCheck = checkDependencies(SiteStore::defaultPath(), "logs");

    if (parser.isSet(checkDepsOption))
    {
        QTextStream(stdout) << QString::fromStdString(formatDependencyCheck(dependencyCheck)) << Qt::endl;
        return dependenciesReady(dependencyCheck) ? 0 : 3;
    }

    MainWindow window(dependencyCheck);
    window.show();

    if (parser.isSet(uiRemoteSmokeTestOption))
    {
        const bool ok = checkRemoteUiObjects(window);
        AppLogger::shutdown();
        return ok ? 0 : 4;
    }

    if (parser.isSet(uiRemoteWorkflowSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkRemoteUiWorkflow(window);
        AppLogger::shutdown();
        return ok ? 0 : 5;
    }

    if (parser.isSet(uiClipboardDragSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkClipboardDragWorkflow(window);
        AppLogger::shutdown();
        return ok ? 0 : 10;
    }

    if (parser.isSet(uiRemoteLiveSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkLiveRemoteUiWorkflow(window);
        AppLogger::shutdown();
        return ok ? 0 : 6;
    }

    if (parser.isSet(uiSavedSiteSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkSavedSiteRemoteUiWorkflow(window, parser.value(uiSavedSiteSmokeTestOption));
        AppLogger::shutdown();
        return ok ? 0 : 9;
    }

    if (parser.isSet(uiRemoteLiveRefreshSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkLiveRemoteRefreshWorkflow(window);
        AppLogger::shutdown();
        return ok ? 0 : 7;
    }

    if (parser.isSet(uiRemoteLiveTransferSmokeTestOption))
    {
        window.setDialogsSuppressedForTesting(true);
        const bool ok = checkLiveRemoteTransferWorkflow(window);
        AppLogger::shutdown();
        return ok ? 0 : 8;
    }

    if (parser.isSet(smokeTestOption))
    {
        QTimer::singleShot(1200, &app, &QCoreApplication::quit);
    }

    const int exitCode = app.exec();
    AppLogger::shutdown();
    return exitCode;
}

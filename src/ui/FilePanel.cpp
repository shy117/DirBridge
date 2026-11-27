#include "ui/FilePanel.h"
#include "ui/UiAppearance.h"
#include "ui_FilePanel.h"

#include <QHeaderView>
#include <QKeySequence>
#include <QShortcut>

FilePanel::FilePanel(Mode mode, QWidget *parent, const QString &initialLocalPath)
    : QWidget(parent)
    , m_mode(mode)
{
    setupUi();
    connectSignals();
    initialize(initialLocalPath);
}

void FilePanel::setupUi()
{
    Ui::filePanel ui;
    ui.setupUi(this);

    m_backButton = ui.backButton;
    m_forwardButton = ui.forwardButton;
    m_upButton = ui.upButton;
    m_refreshButton = ui.refreshButton;
    m_pathEdit = ui.pathEdit;
    m_contentSplitter = ui.contentSplitter;
    m_table = ui.fileTable;
    m_stateLabel = ui.stateLabel;
    for (QPushButton *button : {m_backButton, m_forwardButton, m_upButton, m_refreshButton})
    {
        button->setIcon(ui_appearance::monochromeIcon(button->icon()));
    }

    const bool local = m_mode == Mode::Local;
    const QString prefix = local ? "local" : "remote";
    m_backButton->setObjectName(prefix + "BackButton");
    m_forwardButton->setObjectName(prefix + "ForwardButton");
    m_upButton->setObjectName(prefix + "UpButton");
    m_refreshButton->setObjectName(prefix + "RefreshButton");
    m_pathEdit->setObjectName(prefix + "PathEdit");
    m_table->setObjectName(prefix + "FileTable");
    m_stateLabel->setObjectName(prefix + "StateLabel");
    ui.fileTree->setObjectName(prefix + "FileTree");
    if (local)
    {
        m_localTree = ui.fileTree;
        m_localTree->setEditTriggers(QAbstractItemView::NoEditTriggers);
        m_localTree->setMinimumWidth(180);
    }
    else
    {
        m_remoteTree = ui.fileTree;
        m_remoteTree->setMinimumWidth(160);
    }

    QHeaderView *header = m_table->horizontalHeader();
    header->setSortIndicatorShown(!local);
    const QList<int> fileColumnWidths{175, 75, 80, 150, 80};
    for (int column = 0; column < fileColumnWidths.size(); ++column)
    {
        header->setSectionResizeMode(column, QHeaderView::Interactive);
        m_table->setColumnWidth(column, fileColumnWidths.at(column));
    }

    m_table->installEventFilter(this);
    m_table->viewport()->installEventFilter(this);
    ui.fileTree->viewport()->installEventFilter(this);
    auto *renameShortcut = new QShortcut(QKeySequence(Qt::Key_F2), m_table);
    renameShortcut->setObjectName(prefix + "RenameShortcut");
    renameShortcut->setContext(Qt::WidgetShortcut);
    connect(renameShortcut, &QShortcut::activated, this, &FilePanel::renameSelectedEntry);
    m_contentSplitter->setStretchFactor(0, 0);
    m_contentSplitter->setStretchFactor(1, 1);
    m_contentSplitter->setSizes({220, 620});
}

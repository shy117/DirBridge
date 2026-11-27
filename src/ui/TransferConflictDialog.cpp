#include "ui/TransferConflictDialog.h"

#include "ui/panel_shared.h"
#include "ui_TransferConflictDialog.h"

#include <QSignalBlocker>
#include <QStringList>
#include <QStyle>

namespace
{
void updateItemLabels(
    QLabel &icon, QLabel &details, const TransferConflictDialog::ItemDetails &item, const QString &text)
{
    const auto pixmap = item.kind == TransferConflictDialog::ItemKind::Directory
        ? QStyle::SP_DirIcon
        : QStyle::SP_FileIcon;
    icon.setPixmap(icon.style()->standardIcon(pixmap).pixmap(32, 32));
    details.setText(text);
    details.setToolTip(item.path);
}
}

TransferConflictDialog::TransferConflictDialog(const Options &options, QWidget *parent)
    : QDialog(parent),
      m_options(options)
{
    Ui::transferConflictDialog ui;
    ui.setupUi(this);
    setWindowTitle(directionTitle(options.direction));

    ui.conflictWarningIcon->setPixmap(style()->standardIcon(QStyle::SP_MessageBoxWarning).pixmap(32, 32));
    updateItemLabels(*ui.conflictTargetIcon, *ui.conflictTargetDetails, options.target, itemDetailsText(options.target));
    updateItemLabels(*ui.conflictSourceIcon, *ui.conflictSourceDetails, options.source, itemDetailsText(options.source));

    m_nameEdit = ui.conflictNameEdit;
    m_renameHint = ui.conflictRenameHint;
    m_actionCombo = ui.conflictActionCombo;
    m_applyToAllCheckBox = ui.conflictApplyToAllCheckBox;
    m_confirmButton = ui.conflictConfirmButton;
    m_readOnlyNameStyle = m_nameEdit->styleSheet();
    m_nameEdit->setStyleSheet({});
    m_nameEdit->setFrame(true);
    m_nameEdit->setFixedHeight(m_nameEdit->sizeHint().height());
    m_renameName = options.suggestedName.isEmpty() ? options.source.name : options.suggestedName;

    m_actionCombo->setItemData(0, static_cast<int>(Action::Overwrite));
    m_actionCombo->setItemData(1, static_cast<int>(Action::Skip));
    m_actionCombo->setItemData(2, static_cast<int>(Action::Rename));
    if (!options.allowOverwrite)
    {
        m_actionCombo->removeItem(0);
    }
    if (options.startWithRename)
    {
        m_actionCombo->setCurrentIndex(m_actionCombo->findData(static_cast<int>(Action::Rename)));
    }
    connect(m_actionCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateRenameEditor();
    });
    connect(m_applyToAllCheckBox, &QCheckBox::toggled, this, [this]() {
        updateRenameEditor();
    });
    connect(m_nameEdit, &QLineEdit::textEdited, this, [this](const QString &text) {
        m_renameName = text;
        updateConfirmButton();
    });
    connect(m_confirmButton, &QPushButton::clicked, this, [this]() {
        if (static_cast<Action>(m_actionCombo->currentData().toInt()) == Action::Rename && m_options.validateRename)
        {
            const bool automatic = m_options.allowApplyToAll && m_applyToAllCheckBox->isChecked();
            const QString name = automatic ? m_options.suggestedName : m_nameEdit->text().trimmed();
            const QString error = m_options.validateRename(name);
            if (!error.isEmpty())
            {
                if (automatic)
                {
                    m_options.allowAutomaticRename = false;
                    m_applyToAllCheckBox->setChecked(false);
                }
                m_renameHint->setText(error);
                m_renameHint->show();
                return;
            }
        }
        accept();
    });
    connect(ui.conflictCancelButton, &QPushButton::clicked, this, &QDialog::reject);

    updateRenameEditor();
}

TransferConflictDialog::Decision TransferConflictDialog::decision() const
{
    Decision result;
    if (QDialog::result() != QDialog::Accepted || m_actionCombo == nullptr)
    {
        return result;
    }

    result.action = static_cast<Action>(m_actionCombo->currentData().toInt());
    result.applyToAll = m_options.allowApplyToAll && m_applyToAllCheckBox->isChecked();
    if (result.action == Action::Rename)
    {
        result.newName = result.applyToAll ? m_options.suggestedName : m_nameEdit->text().trimmed();
    }
    return result;
}

QString TransferConflictDialog::directionTitle(Direction direction)
{
    switch (direction)
    {
    case Direction::Upload:
        return "要上传的文件存在";
    case Direction::Download:
        return "要下载的文件存在";
    case Direction::Move:
        return "要移动的文件存在";
    }
    return {};
}

QString TransferConflictDialog::itemDetailsText(const ItemDetails &details)
{
    QStringList lines;
    lines.append(details.modifiedTime.isValid()
            ? details.modifiedTime.toString("yyyy年M月d日, HH:mm:ss")
            : QString("修改时间未知"));
    if (details.kind == ItemKind::File && details.size >= 0)
    {
        lines.append(panel_shared::formatFileSize(details.size));
    }
    return lines.join('\n');
}

void TransferConflictDialog::updateRenameEditor()
{
    const bool renaming = static_cast<Action>(m_actionCombo->currentData().toInt()) == Action::Rename;
    const bool canApplyToAll = m_options.allowApplyToAll && (!renaming || m_options.allowAutomaticRename);
    const QSignalBlocker blocker(m_applyToAllCheckBox);
    m_applyToAllCheckBox->setVisible(canApplyToAll);
    if (!canApplyToAll)
    {
        m_applyToAllCheckBox->setChecked(false);
    }
    const bool automatic = renaming && m_applyToAllCheckBox->isChecked();
    const bool editable = renaming && !automatic;
    m_nameEdit->setReadOnly(!editable);
    m_nameEdit->setFrame(editable);
    m_nameEdit->setFocusPolicy(editable ? Qt::StrongFocus : Qt::NoFocus);
    m_nameEdit->setStyleSheet(editable ? QString() : m_readOnlyNameStyle);
    m_nameEdit->setText(renaming ? (automatic ? m_options.suggestedName : m_renameName) : m_options.source.name);
    if (editable)
    {
        m_nameEdit->setFocus();
        m_nameEdit->selectAll();
    }
    m_renameHint->setText(m_options.renameHint);
    m_renameHint->setVisible(renaming && !m_options.renameHint.isEmpty());
    updateConfirmButton();
}

void TransferConflictDialog::updateConfirmButton()
{
    const bool renaming = static_cast<Action>(m_actionCombo->currentData().toInt()) == Action::Rename;
    m_confirmButton->setEnabled(!renaming || !m_nameEdit->text().trimmed().isEmpty());
}

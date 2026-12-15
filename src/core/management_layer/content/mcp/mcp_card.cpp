#include "mcp_card.h"

#include "mcp_server.h"

#include <ui/design_system/design_system.h>
#include <ui/widgets/button/button.h>
#include <ui/widgets/label/label.h>

#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QStandardPaths>
#include <QUrl>


namespace ManagementLayer {

class McpCard::Implementation
{
public:
    Implementation(McpCard* _q, McpServer* _server);

    void updateState();
    void saveDesktopBundle();

    McpCard* q = nullptr;
    McpServer* server = nullptr;
    QGridLayout* layout = nullptr;
    H5Label* title = nullptr;
    Body1Label* status = nullptr;
    Button* toggleButton = nullptr;
    Button* claudeCodeButton = nullptr;
    Button* claudeDesktopButton = nullptr;
    Body2Label* hint = nullptr;
};

McpCard::Implementation::Implementation(McpCard* _q, McpServer* _server)
    : q(_q)
    , server(_server)
    , layout(new QGridLayout)
    , title(new H5Label(_q))
    , status(new Body1Label(_q))
    , toggleButton(new Button(_q))
    , claudeCodeButton(new Button(_q))
    , claudeDesktopButton(new Button(_q))
    , hint(new Body2Label(_q))
{
    hint->hide();

    layout->setContentsMargins({});
    layout->setSpacing(0);
    layout->addWidget(title, 0, 0);
    layout->addWidget(status, 1, 0);
    auto buttonsLayout = new QHBoxLayout;
    buttonsLayout->setContentsMargins({});
    buttonsLayout->setSpacing(0);
    buttonsLayout->addWidget(toggleButton);
    buttonsLayout->addWidget(claudeCodeButton);
    buttonsLayout->addWidget(claudeDesktopButton);
    buttonsLayout->addStretch();
    layout->addLayout(buttonsLayout, 2, 0);
    layout->addWidget(hint, 3, 0);
    q->setContentLayout(layout);
}

void McpCard::Implementation::updateState()
{
    if (!server->isEnabled()) {
        status->setText(McpCard::tr("Off. Claude can't read or edit your projects."));
    } else if (server->isListening()) {
        status->setText(McpCard::tr("On. Claude Code and Claude Desktop on this computer can read "
                                    "and edit the open project, Ctrl+Z undoes their changes."));
    } else {
        status->setText(McpCard::tr("Can't open port %1: %2")
                            .arg(server->port())
                            .arg(server->errorString()));
    }
    toggleButton->setText(server->isEnabled() ? McpCard::tr("Turn off")
                                              : McpCard::tr("Turn on"));
    claudeCodeButton->setText(McpCard::tr("Copy command for Claude Code"));
    claudeDesktopButton->setText(McpCard::tr("Add to Claude Desktop"));
    claudeCodeButton->setEnabled(server->isEnabled());
    claudeDesktopButton->setEnabled(server->isEnabled());
}

void McpCard::Implementation::saveDesktopBundle()
{
    auto folder = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
    if (folder.isEmpty()) {
        folder = QDir::homePath();
    }
    const auto path = QFileDialog::getSaveFileName(
        q, McpCard::tr("Save the Claude Desktop extension"),
        QDir(folder).filePath(QStringLiteral("Jenny Script.mcpb")),
        McpCard::tr("Claude Desktop extension (*.mcpb)"));
    if (path.isEmpty()) {
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || file.write(server->claudeDesktopBundle()) < 0) {
        hint->setText(McpCard::tr("Can't save the file: %1").arg(file.errorString()));
        hint->show();
        return;
    }
    file.close();

    //
    // Claude Desktop opens .mcpb files and shows its install dialog
    //
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    hint->setText(McpCard::tr("Saved. In Claude Desktop click Install. If it didn't open, "
                              "double-click the file you saved."));
    hint->show();
}


// ****


McpCard::McpCard(McpServer* _server, QWidget* _parent)
    : Card(_parent)
    , d(new Implementation(this, _server))
{
    connect(d->toggleButton, &Button::clicked, this,
            [this] { d->server->setEnabled(!d->server->isEnabled()); });
    connect(d->claudeCodeButton, &Button::clicked, this, [this] {
        QGuiApplication::clipboard()->setText(d->server->claudeCodeCommand());
        d->hint->setText(tr("Copied. Paste it in a terminal (PowerShell on Windows, Terminal on "
                            "Mac), press Enter, then open Claude Code again."));
        d->hint->show();
    });
    connect(d->claudeDesktopButton, &Button::clicked, this, [this] { d->saveDesktopBundle(); });
    connect(d->server, &McpServer::stateChanged, this, [this] { d->updateState(); });

    updateTranslations();
    designSystemChangeEvent(nullptr);
}

McpCard::~McpCard() = default;

void McpCard::updateTranslations()
{
    d->title->setText(tr("Claude"));
    d->updateState();
}

void McpCard::designSystemChangeEvent(DesignSystemChangeEvent* _event)
{
    Card::designSystemChangeEvent(_event);

    setBackgroundColor(Ui::DesignSystem::color().background());

    auto titleColor = Ui::DesignSystem::color().onBackground();
    titleColor.setAlphaF(Ui::DesignSystem::inactiveTextOpacity());
    auto titleMargins = Ui::DesignSystem::label().margins().toMargins();
    titleMargins.setBottom(Ui::DesignSystem::compactLayout().px12());
    d->title->setBackgroundColor(Ui::DesignSystem::color().background());
    d->title->setTextColor(titleColor);
    d->title->setContentsMargins(titleMargins);

    for (auto label : std::initializer_list<AbstractLabel*>{ d->status, d->hint }) {
        label->setBackgroundColor(Ui::DesignSystem::color().background());
        label->setTextColor(Ui::DesignSystem::color().onBackground());
        label->setContentsMargins(Ui::DesignSystem::label().margins().toMargins());
    }

    for (auto button : { d->toggleButton, d->claudeCodeButton, d->claudeDesktopButton }) {
        button->setBackgroundColor(Ui::DesignSystem::color().accent());
        button->setTextColor(Ui::DesignSystem::color().accent());
    }

    d->layout->setContentsMargins(0, 0, 0, Ui::DesignSystem::layout().px8());
}

} // namespace ManagementLayer

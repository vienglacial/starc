#pragma once

#include <ui/widgets/card/card.h>

namespace ManagementLayer {

class McpServer;

/**
 * @brief Settings card of the Claude connection: on and off, setup for Claude Code and Desktop
 */
class McpCard : public Card
{
    Q_OBJECT

public:
    McpCard(McpServer* _server, QWidget* _parent = nullptr);
    ~McpCard() override;

protected:
    void updateTranslations() override;
    void designSystemChangeEvent(DesignSystemChangeEvent* _event) override;

private:
    class Implementation;
    QScopedPointer<Implementation> d;
};

} // namespace ManagementLayer

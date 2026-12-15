#pragma once

#include <QObject>
#include <QScopedPointer>

namespace ManagementLayer {

class ProjectManager;

/**
 * @brief Jenny Script fork: lets Claude Code and Claude Desktop read and edit the open project
 *
 * An MCP server (Streamable HTTP, tools only) on 127.0.0.1. Every request must carry the token of
 * the application, kept in the settings. Claude Code connects to it directly, Claude Desktop
 * through a small bundle the settings card saves (see claudeDesktopBundle()). Edits go through the
 * models, so they show in the editor at once and Ctrl+Z undoes them.
 */
class McpServer : public QObject
{
    Q_OBJECT

public:
    explicit McpServer(ProjectManager* _projectManager, QObject* _parent = nullptr);
    ~McpServer() override;

    /**
     * @brief The connection is on unless the writer turned it off
     */
    bool isEnabled() const;
    void setEnabled(bool _enabled);

    /**
     * @brief Is the server listening, and why not
     */
    bool isListening() const;
    QString errorString() const;

    int port() const;

    /**
     * @brief Command for Claude Code and bundle for Claude Desktop, both carry the token
     */
    QString claudeCodeCommand() const;
    QByteArray claudeDesktopBundle() const;

signals:
    /**
     * @brief The server started, stopped or failed
     */
    void stateChanged();

    /**
     * @brief Claude changed a document
     */
    void documentEdited(const QString& _toolTitle);

private:
    class Implementation;
    QScopedPointer<Implementation> d;
};

} // namespace ManagementLayer

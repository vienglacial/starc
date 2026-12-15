#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QVector>

#include <corelib_global.h>

#include <functional>

namespace BusinessLayer {

/**
 * @brief Jenny Script fork: an HTTP request read from a socket buffer
 */
struct CORE_LIBRARY_EXPORT McpHttpRequest {
    enum class State {
        Incomplete, //!< wait for more data
        Complete,
        Bad, //!< not HTTP, or too big: answer 400 and close
    };
    State state = State::Incomplete;
    QByteArray method;
    QByteArray path;
    //
    // Header names are lower case
    //
    QHash<QByteArray, QByteArray> headers;
    QByteArray body;
    //
    // Bytes of the buffer used by this request
    //
    int size = 0;
};

/**
 * @brief An HTTP response to write to the socket
 */
struct CORE_LIBRARY_EXPORT McpHttpResponse {
    int status = 200;
    QByteArray contentType;
    QByteArray body;
    QVector<QPair<QByteArray, QByteArray>> headers;

    QByteArray toBytes() const;
};

/**
 * @brief Read the first HTTP request of _buffer
 */
CORE_LIBRARY_EXPORT McpHttpRequest parseMcpHttpRequest(const QByteArray& _buffer);

/**
 * @brief Result of an MCP tool, the text is shown to Claude
 */
struct CORE_LIBRARY_EXPORT McpToolResult {
    bool isError = false;
    QString text;
};

/**
 * @brief A minimal MCP server: tools only, Streamable HTTP without SSE streams
 *
 * The server listens on 127.0.0.1 only and every request must carry the token of the
 * application as "Authorization: Bearer <token>", so that web pages and other programs
 * can't send edits.
 */
class CORE_LIBRARY_EXPORT McpProtocol
{
public:
    using ToolHandler = std::function<McpToolResult(const QString&, const QJsonObject&)>;

    McpProtocol(const QString& _version, const QString& _token, const QJsonArray& _tools,
                const QString& _instructions, const ToolHandler& _handler);

    /**
     * @brief Answer a JSON-RPC message, an empty object means no answer (notification)
     */
    QJsonObject handleMessage(const QJsonObject& _message) const;

    /**
     * @brief Answer an HTTP request sent to the MCP endpoint
     */
    McpHttpResponse handleHttp(const McpHttpRequest& _request) const;

    /**
     * @brief Protocol version to answer for the version the client asks
     */
    static QString negotiatedVersion(const QString& _requested);

private:
    QString m_version;
    QString m_token;
    QJsonArray m_tools;
    QString m_instructions;
    ToolHandler m_handler;
};

/**
 * @brief Path of the MCP endpoint
 */
CORE_LIBRARY_EXPORT QByteArray mcpEndpointPath();

/**
 * @brief Command that adds the server to Claude Code
 */
CORE_LIBRARY_EXPORT QString claudeCodeCommand(int _port, const QString& _token);

/**
 * @brief MCP bundle (.mcpb) for Claude Desktop: a zip with a manifest and a small Node.js script
 *        that passes messages between Claude Desktop (stdio) and the application (HTTP)
 * @note When the application is closed, the script still lists the tools and tells Claude to ask
 *       the writer to open it
 */
CORE_LIBRARY_EXPORT QByteArray claudeDesktopBundle(const QString& _version, int _port,
                                                   const QString& _token,
                                                   const QJsonArray& _tools);

} // namespace BusinessLayer

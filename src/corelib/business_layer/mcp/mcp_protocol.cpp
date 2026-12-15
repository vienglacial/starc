#include "mcp_protocol.h"

#include <QBuffer>
#include <QJsonDocument>
#include <QSet>
#include <qtzip/QtZipWriter>


namespace BusinessLayer {

namespace {

/**
 * @brief Limits of a request, the biggest real one is a long screenplay sent back as Fountain
 */
constexpr int kMaxHeadersSize = 64 * 1024;
constexpr int kMaxBodySize = 16 * 1024 * 1024;

const QString kLatestProtocolVersion = QStringLiteral("2025-11-25");

QJsonObject jsonRpcError(const QJsonValue& _id, int _code, const QString& _message)
{
    return { { "jsonrpc", "2.0" },
             { "id", _id },
             { "error", QJsonObject{ { "code", _code }, { "message", _message } } } };
}

QJsonObject jsonRpcResult(const QJsonValue& _id, const QJsonObject& _result)
{
    return { { "jsonrpc", "2.0" }, { "id", _id }, { "result", _result } };
}

McpHttpResponse jsonResponse(int _status, const QJsonObject& _body)
{
    McpHttpResponse response;
    response.status = _status;
    response.contentType = "application/json";
    response.body = QJsonDocument(_body).toJson(QJsonDocument::Compact);
    return response;
}

/**
 * @brief Pages served by this computer may call the server, other web sites may not
 */
bool isAllowedOrigin(const QByteArray& _origin)
{
    if (_origin.isEmpty()) {
        return true;
    }
    for (const auto& host : { QByteArrayLiteral("http://127.0.0.1"),
                              QByteArrayLiteral("http://localhost"),
                              QByteArrayLiteral("http://[::1]") }) {
        if (_origin == host || _origin.startsWith(host + ':')) {
            return true;
        }
    }
    return false;
}

QByteArray statusText(int _status)
{
    switch (_status) {
    case 200:
        return "OK";
    case 202:
        return "Accepted";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 413:
        return "Payload Too Large";
    default:
        return "Internal Server Error";
    }
}

} // namespace


QByteArray McpHttpResponse::toBytes() const
{
    QByteArray result = "HTTP/1.1 " + QByteArray::number(status) + ' ' + statusText(status)
        + "\r\n";
    if (!contentType.isEmpty()) {
        result += "Content-Type: " + contentType + "\r\n";
    }
    result += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    result += "Cache-Control: no-store\r\n";
    for (const auto& header : headers) {
        result += header.first + ": " + header.second + "\r\n";
    }
    result += "\r\n";
    result += body;
    return result;
}

McpHttpRequest parseMcpHttpRequest(const QByteArray& _buffer)
{
    McpHttpRequest request;
    const int headersEnd = _buffer.indexOf("\r\n\r\n");
    if (headersEnd < 0) {
        request.state = _buffer.size() > kMaxHeadersSize ? McpHttpRequest::State::Bad
                                                         : McpHttpRequest::State::Incomplete;
        return request;
    }
    if (headersEnd > kMaxHeadersSize) {
        request.state = McpHttpRequest::State::Bad;
        return request;
    }

    const auto lines = _buffer.left(headersEnd).split('\n');
    const auto requestLine = lines.constFirst().trimmed().split(' ');
    if (requestLine.size() != 3 || !requestLine.at(2).startsWith("HTTP/1.")) {
        request.state = McpHttpRequest::State::Bad;
        return request;
    }
    request.method = requestLine.at(0);
    request.path = requestLine.at(1);
    if (const int query = request.path.indexOf('?'); query >= 0) {
        request.path.truncate(query);
    }
    for (int index = 1; index < lines.size(); ++index) {
        const auto line = lines.at(index).trimmed();
        const int colon = line.indexOf(':');
        if (colon <= 0) {
            continue;
        }
        request.headers.insert(line.left(colon).trimmed().toLower(), line.mid(colon + 1).trimmed());
    }

    //
    // Clients of the server send the length of the body, chunked bodies are not supported
    //
    if (request.headers.contains("transfer-encoding")) {
        request.state = McpHttpRequest::State::Bad;
        return request;
    }
    bool isNumber = true;
    const auto contentLength = request.headers.value("content-length", "0").toLongLong(&isNumber);
    if (!isNumber || contentLength < 0 || contentLength > kMaxBodySize) {
        request.state = McpHttpRequest::State::Bad;
        return request;
    }
    const int bodyStart = headersEnd + 4;
    if (_buffer.size() - bodyStart < contentLength) {
        return request;
    }

    request.body = _buffer.mid(bodyStart, static_cast<int>(contentLength));
    request.size = bodyStart + static_cast<int>(contentLength);
    request.state = McpHttpRequest::State::Complete;
    return request;
}


// ****


McpProtocol::McpProtocol(const QString& _version, const QString& _token, const QJsonArray& _tools,
                         const QString& _instructions, const ToolHandler& _handler)
    : m_version(_version)
    , m_token(_token)
    , m_tools(_tools)
    , m_instructions(_instructions)
    , m_handler(_handler)
{
}

QString McpProtocol::negotiatedVersion(const QString& _requested)
{
    static const QSet<QString> kSupported = {
        kLatestProtocolVersion,
        QStringLiteral("2025-06-18"),
        QStringLiteral("2025-03-26"),
        QStringLiteral("2024-11-05"),
    };
    return kSupported.contains(_requested) ? _requested : kLatestProtocolVersion;
}

QJsonObject McpProtocol::handleMessage(const QJsonObject& _message) const
{
    //
    // Responses and notifications of the client get no answer
    //
    if (!_message.contains("method") || !_message.contains("id")) {
        return {};
    }

    const auto id = _message.value("id");
    const auto method = _message.value("method").toString();
    const auto params = _message.value("params").toObject();

    if (method == QLatin1String("initialize")) {
        QJsonObject result{
            { "protocolVersion",
              negotiatedVersion(params.value("protocolVersion").toString()) },
            { "capabilities", QJsonObject{ { "tools", QJsonObject{ { "listChanged", false } } } } },
            { "serverInfo",
              QJsonObject{ { "name", "jenny-script" },
                           { "title", "Jenny Script" },
                           { "version", m_version } } },
        };
        if (!m_instructions.isEmpty()) {
            result["instructions"] = m_instructions;
        }
        return jsonRpcResult(id, result);
    }

    if (method == QLatin1String("ping")) {
        return jsonRpcResult(id, {});
    }

    if (method == QLatin1String("tools/list")) {
        if (params.contains("cursor")) {
            return jsonRpcError(id, -32602, QStringLiteral("Invalid cursor"));
        }
        return jsonRpcResult(id, { { "tools", m_tools } });
    }

    if (method == QLatin1String("tools/call")) {
        const auto name = params.value("name").toString();
        bool isKnown = false;
        for (const auto& tool : m_tools) {
            if (tool.toObject().value("name").toString() == name) {
                isKnown = true;
                break;
            }
        }
        if (!isKnown) {
            return jsonRpcError(id, -32602, QStringLiteral("Unknown tool: %1").arg(name));
        }

        const auto toolResult = m_handler ? m_handler(name, params.value("arguments").toObject())
                                          : McpToolResult{ true, QStringLiteral("No handler") };
        return jsonRpcResult(
            id,
            { { "content",
                QJsonArray{ QJsonObject{ { "type", "text" }, { "text", toolResult.text } } } },
              { "isError", toolResult.isError } });
    }

    return jsonRpcError(id, -32601, QStringLiteral("Method not found: %1").arg(method));
}

McpHttpResponse McpProtocol::handleHttp(const McpHttpRequest& _request) const
{
    if (_request.path != mcpEndpointPath()) {
        return jsonResponse(404, { { "error", "Not found" } });
    }

    if (!isAllowedOrigin(_request.headers.value("origin"))) {
        return jsonResponse(403, { { "error", "Origin not allowed" } });
    }

    if (m_token.isEmpty()
        || _request.headers.value("authorization") != "Bearer " + m_token.toUtf8()) {
        return jsonResponse(401, { { "error", "Missing or wrong Authorization header" } });
    }

    if (_request.method != "POST") {
        auto response = jsonResponse(405, { { "error", "Only POST is supported" } });
        response.headers.append(qMakePair(QByteArray("Allow"), QByteArray("POST")));
        return response;
    }

    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(_request.body, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return jsonResponse(400, jsonRpcError(QJsonValue::Null, -32700, QStringLiteral("Parse error")));
    }

    const auto reply = handleMessage(document.object());
    if (reply.isEmpty()) {
        McpHttpResponse accepted;
        accepted.status = 202;
        return accepted;
    }
    return jsonResponse(200, reply);
}

QByteArray mcpEndpointPath()
{
    return QByteArrayLiteral("/mcp");
}

QString claudeCodeCommand(int _port, const QString& _token)
{
    return QStringLiteral("claude mcp add --transport http --scope user jenny-script "
                          "http://127.0.0.1:%1%2 --header \"Authorization: Bearer %3\"")
        .arg(_port)
        .arg(QString::fromLatin1(mcpEndpointPath()), _token);
}

QByteArray claudeDesktopBundle(const QString& _version, int _port, const QString& _token,
                               const QJsonArray& _tools)
{
    QJsonArray toolSummaries;
    for (const auto& tool : _tools) {
        const auto object = tool.toObject();
        toolSummaries.append(QJsonObject{ { "name", object.value("name") },
                                          { "description", object.value("title") } });
    }

    const QJsonObject manifest{
        { "manifest_version", "0.3" },
        { "name", "jenny-script" },
        { "display_name", "Jenny Script" },
        { "version", _version },
        { "description",
          "Read and edit the screenplay open in Jenny Script on this computer." },
        { "author", QJsonObject{ { "name", "Jenny Pixel Studio" } } },
        { "server",
          QJsonObject{
              { "type", "node" },
              { "entry_point", "server/index.js" },
              { "mcp_config",
                QJsonObject{ { "command", "node" },
                             { "args", QJsonArray{ "${__dirname}/server/index.js" } },
                             { "env",
                               QJsonObject{ { "JENNY_SCRIPT_PORT", QString::number(_port) },
                                            { "JENNY_SCRIPT_TOKEN", _token } } } } },
          } },
        { "tools", toolSummaries },
        { "compatibility",
          QJsonObject{ { "platforms", QJsonArray{ "darwin", "win32" } },
                       { "runtimes", QJsonObject{ { "node", ">=16.0.0" } } } } },
    };

    QString script = QStringLiteral(R"JS('use strict';
// Jenny Script for Claude Desktop: passes MCP messages between Claude Desktop (stdin, stdout)
// and the Jenny Script application on this computer (HTTP on 127.0.0.1). Generated by the app.
const http = require('http');
const readline = require('readline');

const PORT = Number(process.env.JENNY_SCRIPT_PORT || '%PORT%');
const TOKEN = process.env.JENNY_SCRIPT_TOKEN || '';
const VERSION = '%VERSION%';
const TOOLS = %TOOLS%;
const PROTOCOL_VERSIONS = ['2025-11-25', '2025-06-18', '2025-03-26', '2024-11-05'];
const NOT_OPEN = 'Jenny Script is not open, or its Claude connection is turned off. Ask the '
    + 'writer to open Jenny Script with their project (and turn the connection on in Settings), '
    + 'then try again.';
const WRONG_KEY = 'Jenny Script refused the key of this extension. Ask the writer to install the '
    + 'Claude Desktop extension again from Jenny Script (Settings, Claude).';

function send(message) {
    process.stdout.write(JSON.stringify(message) + '\n');
}

function post(body) {
    return new Promise((resolve, reject) => {
        const request = http.request({
            host: '127.0.0.1',
            port: PORT,
            path: '/mcp',
            method: 'POST',
            headers: {
                'Content-Type': 'application/json',
                'Accept': 'application/json, text/event-stream',
                'Authorization': 'Bearer ' + TOKEN,
                'Content-Length': Buffer.byteLength(body),
            },
        }, (response) => {
            const chunks = [];
            response.on('data', (chunk) => chunks.push(chunk));
            response.on('end', () => resolve({
                status: response.statusCode,
                body: Buffer.concat(chunks).toString('utf8'),
            }));
        });
        request.on('error', reject);
        request.setTimeout(120000, () => request.destroy(new Error('timeout')));
        request.end(body);
    });
}

function answerOffline(message, reason) {
    if (message.id === undefined || message.id === null) {
        return;
    }
    const reply = (result) => send({ jsonrpc: '2.0', id: message.id, result });
    switch (message.method) {
    case 'initialize': {
        const requested = message.params && message.params.protocolVersion;
        reply({
            protocolVersion: PROTOCOL_VERSIONS.includes(requested) ? requested : PROTOCOL_VERSIONS[0],
            capabilities: { tools: {} },
            serverInfo: { name: 'jenny-script', title: 'Jenny Script', version: VERSION },
        });
        return;
    }
    case 'ping':
        reply({});
        return;
    case 'tools/list':
        reply({ tools: TOOLS });
        return;
    case 'tools/call':
        reply({ content: [{ type: 'text', text: reason }], isError: true });
        return;
    default:
        send({ jsonrpc: '2.0', id: message.id, error: { code: -32601, message: 'Method not found' } });
    }
}

async function handle(line) {
    if (!line.trim()) {
        return;
    }
    let message;
    try {
        message = JSON.parse(line);
    } catch (error) {
        send({ jsonrpc: '2.0', id: null, error: { code: -32700, message: 'Parse error' } });
        return;
    }
    try {
        const response = await post(line);
        if (response.status === 202) {
            return;
        }
        if (response.status === 401) {
            answerOffline(message, WRONG_KEY);
            return;
        }
        if (response.status !== 200) {
            throw new Error('HTTP ' + response.status);
        }
        send(JSON.parse(response.body));
    } catch (error) {
        answerOffline(message, NOT_OPEN);
    }
}

let queue = Promise.resolve();
readline.createInterface({ input: process.stdin }).on('line', (line) => {
    queue = queue.then(() => handle(line));
});
)JS");
    script.replace(QLatin1String("%PORT%"), QString::number(_port));
    script.replace(QLatin1String("%VERSION%"), _version);
    script.replace(QLatin1String("%TOOLS%"),
                   QString::fromUtf8(QJsonDocument(_tools).toJson(QJsonDocument::Compact)));

    QByteArray bundle;
    QBuffer buffer(&bundle);
    buffer.open(QIODevice::WriteOnly);
    {
        QtZipWriter zip(&buffer);
        zip.addFile(QStringLiteral("manifest.json"), QJsonDocument(manifest).toJson());
        zip.addFile(QStringLiteral("server/index.js"), script.toUtf8());
        zip.close();
    }
    return bundle;
}

} // namespace BusinessLayer

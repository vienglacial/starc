#include <business_layer/export/docx_fonts.h>
#include <business_layer/export/google_doc_sync.h>
#include <business_layer/export/screenplay/screenplay_dossier.h>
#include <business_layer/export/screenplay/screenplay_export_options.h>
#include <business_layer/export/screenplay/screenplay_fountain_exporter.h>
#include <business_layer/import/fountain_text_normalizer.h>
#include <business_layer/import/import_options.h>
#include <business_layer/import/screenplay/screenplay_fountain_importer.h>
#include <business_layer/import/screenplay/screenplay_google_doc_importer.h>
#include <business_layer/mcp/mcp_protocol.h>
#include <business_layer/mcp/screenplay_mcp_tools.h>
#include <business_layer/model/screenplay/screenplay_dictionaries_model.h>
#include <business_layer/model/screenplay/screenplay_information_model.h>
#include <business_layer/model/screenplay/text/screenplay_text_model.h>
#include <business_layer/model/simple_text/simple_text_model.h>
#include <business_layer/model/text/text_model_group_item.h>
#include <business_layer/templates/text_template.h>
#include <domain/document_object.h>
#include <domain/objects_builder.h>

#include <QBuffer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTemporaryDir>
#include <QXmlStreamReader>
#include <QtTest>
#include <qtzip/QtZipReader>
#include <qtzip/QtZipWriter>

#include <memory>

using BusinessLayer::FountainTextNormalizer;

namespace {

using Paragraph = QPair<QString, QString>;

/**
 * @brief Extract (type, text) of screenplay paragraphs from the importer XML
 */
QVector<Paragraph> paragraphs(const QString& _xml)
{
    static const QSet<QString> kTypes = {
        "scene_heading", "action", "character", "parenthetical", "dialogue", "transition",
    };
    QVector<Paragraph> result;
    QString currentType;
    QXmlStreamReader reader(_xml);
    while (!reader.atEnd()) {
        reader.readNext();
        if (!reader.isStartElement()) {
            continue;
        }
        const auto name = reader.name().toString();
        if (kTypes.contains(name)) {
            currentType = name;
        } else if (name == "v" && !currentType.isEmpty()) {
            result.append({ currentType, reader.readElementText().trimmed() });
            currentType.clear();
        }
    }
    return result;
}

QVector<Paragraph> import(const QString& _fountain)
{
    BusinessLayer::ScreenplayFountainImporter importer;
    return paragraphs(importer.screenplayText("\n" + _fountain).text);
}

QStringList textsOf(const QVector<Paragraph>& _paragraphs, const QString& _type)
{
    QStringList texts;
    for (const auto& paragraph : _paragraphs) {
        if (paragraph.first == _type) {
            texts.append(paragraph.second);
        }
    }
    return texts;
}

} // namespace


/**
 * @brief Paragraph of a Google Doc: text and indent in pixels, a negative indent is right aligned
 */
using DocParagraph = QPair<QString, int>;

QVector<Paragraph> importGoogleDoc(const BusinessLayer::ScreenplayGoogleDocImporter& _importer,
                                   const QVector<DocParagraph>& _paragraphs)
{
    QTextDocument document;
    QTextCursor cursor(&document);
    for (int index = 0; index < _paragraphs.size(); ++index) {
        if (index > 0) {
            cursor.insertBlock();
        }
        QTextBlockFormat format;
        if (_paragraphs.at(index).second < 0) {
            format.setAlignment(Qt::AlignRight);
        } else {
            format.setLeftMargin(_paragraphs.at(index).second);
        }
        cursor.setBlockFormat(format);
        cursor.insertText(_paragraphs.at(index).first);
    }
    return paragraphs(_importer.parseDocument(BusinessLayer::ImportOptions(), document));
}

constexpr int kDialogue = 96;
constexpr int kParenthetical = 154;
constexpr int kCharacter = 211;

namespace {

using BusinessLayer::GoogleDocContent;
using BusinessLayer::GoogleDocParagraph;
using BusinessLayer::GoogleDocTextStyle;

GoogleDocTextStyle courier(bool _bold = false)
{
    GoogleDocTextStyle style;
    style.fontFamily = "Courier New";
    style.fontSize = 12;
    style.bold = _bold;
    return style;
}

/**
 * @brief A Doc of paragraphs with the given texts and indents
 */
GoogleDocContent docContent(const QVector<QPair<QString, qreal>>& _paragraphs)
{
    GoogleDocContent content;
    for (const auto& item : _paragraphs) {
        GoogleDocParagraph paragraph;
        paragraph.text = item.first;
        paragraph.style.indentStart = item.second;
        paragraph.style.indentFirstLine = item.second;
        if (!paragraph.text.isEmpty()) {
            paragraph.runs.append({ static_cast<int>(paragraph.text.size()), courier() });
        }
        content.paragraphs.append(paragraph);
    }
    return content;
}

GoogleDocContent docContent(const QStringList& _texts)
{
    QVector<QPair<QString, qreal>> paragraphs;
    for (const auto& text : _texts) {
        paragraphs.append({ text, 0 });
    }
    return docContent(paragraphs);
}

/**
 * @brief Body of a Doc after the requests, applied as Google Docs does it
 */
struct AppliedRequests {
    QString body;
    QString error;
    int deleted = 0;
    int inserted = 0;
    int paragraphStyles = 0;
    int textStyles = 0;
    QVector<QJsonObject> paragraphStyleRequests;
};

AppliedRequests applyRequests(const GoogleDocContent& _doc, const QJsonArray& _requests)
{
    AppliedRequests result;
    result.body = _doc.text() + "\n";
    bool areStylesStarted = false;
    for (const auto& item : _requests) {
        const auto request = item.toObject();
        if (request.contains("deleteContentRange")) {
            const auto range = request["deleteContentRange"].toObject()["range"].toObject();
            const int start = range["startIndex"].toInt();
            const int end = range["endIndex"].toInt();
            //
            // The last new line of the body can't be deleted
            //
            if (areStylesStarted || start < 1 || end <= start || end > result.body.size()) {
                result.error = QString("bad delete %1-%2").arg(start).arg(end);
                return result;
            }
            result.body.remove(start - 1, end - start);
            result.deleted += end - start;
        } else if (request.contains("insertText")) {
            const auto insert = request["insertText"].toObject();
            const int index = insert["location"].toObject()["index"].toInt();
            const auto text = insert["text"].toString();
            if (areStylesStarted || index < 1 || index > result.body.size() || text.isEmpty()) {
                result.error = QString("bad insert at %1").arg(index);
                return result;
            }
            result.body.insert(index - 1, text);
            result.inserted += text.size();
        } else {
            areStylesStarted = true;
            const auto key = request.contains("updateParagraphStyle") ? "updateParagraphStyle"
                                                                       : "updateTextStyle";
            const auto update = request[key].toObject();
            const auto range = update["range"].toObject();
            const int start = range["startIndex"].toInt();
            const int end = range["endIndex"].toInt();
            if (!request.contains(key) || start < 1 || end <= start
                || end > result.body.size() + 1 || update["fields"].toString().isEmpty()) {
                result.error = QString("bad style %1-%2").arg(start).arg(end);
                return result;
            }
            if (request.contains("updateParagraphStyle")) {
                ++result.paragraphStyles;
                result.paragraphStyleRequests.append(update);
            } else {
                ++result.textStyles;
            }
        }
    }
    return result;
}

QByteArray docxOf(const QString& _documentBody, const QString& _styles)
{
    const QString namespaces
        = R"(xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main")";
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    {
        QtZipWriter zip(&buffer);
        zip.addFile("[Content_Types].xml", "<Types/>");
        zip.addFile("word/document.xml",
                    QString("<w:document %1><w:body>%2<w:sectPr/></w:body></w:document>")
                        .arg(namespaces, _documentBody)
                        .toUtf8());
        zip.addFile("word/styles.xml",
                    QString("<w:styles %1>%2</w:styles>").arg(namespaces, _styles).toUtf8());
        zip.close();
    }
    return buffer.data();
}

/**
 * @brief A screenplay model loaded from a Fountain text, as the app loads a document
 */
struct ScreenplayFixture {
    explicit ScreenplayFixture(const QString& _fountain)
        : document(Domain::ObjectsBuilder::createDocument(
            {}, QUuid::createUuid(), Domain::DocumentObjectType::ScreenplayText,
            BusinessLayer::ScreenplayFountainImporter()
                .screenplayText(QLatin1Char('\n') + _fountain, false)
                .text.toUtf8(),
            {}))
    {
        model.setInformationModel(&information);
        model.setDictionariesModel(&dictionaries);
        model.setDocument(document.get());
    }

    QStringList sceneTexts() const
    {
        QStringList texts;
        for (const auto scene : BusinessLayer::ScreenplayMcpTools::scenes(&model)) {
            texts.append(BusinessLayer::ScreenplayMcpTools::sceneToFountain(scene));
        }
        return texts;
    }

    std::unique_ptr<Domain::DocumentObject> document;
    BusinessLayer::ScreenplayInformationModel information;
    BusinessLayer::ScreenplayDictionariesModel dictionaries;
    BusinessLayer::ScreenplayTextModel model;
};

const char* const kTwoScenes = "NỘI. NHÀ - NGÀY\n\n"
                               "Mưa rơi.\n\n"
                               "KHA\n"
                               "(thì thầm)\n"
                               "Chào em.\n\n"
                               "NGOẠI. SÂN - ĐÊM\n\n"
                               "Mưa rơi.";

BusinessLayer::McpProtocol testProtocol()
{
    return BusinessLayer::McpProtocol(
        "1.0", "secret", BusinessLayer::ScreenplayMcpTools::toolDefinitions(), "Read first.",
        [](const QString& _name, const QJsonObject& _arguments) {
            return BusinessLayer::McpToolResult{ _name == "replace_text",
                                                 _name + ":" + _arguments.value("x").toString() };
        });
}

BusinessLayer::McpHttpRequest httpRequest(const QByteArray& _method, const QByteArray& _body,
                                          const QByteArray& _extraHeaders = {})
{
    const QByteArray raw = _method + " /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        + "Authorization: Bearer secret\r\nContent-Length: " + QByteArray::number(_body.size())
        + "\r\n" + _extraHeaders + "\r\n" + _body;
    return BusinessLayer::parseMcpHttpRequest(raw);
}

} // namespace

class FountainImportTest : public QObject
{
    Q_OBJECT

private slots:
    void mcpScreenplayIsReadByScenePosition()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        QCOMPARE(BusinessLayer::ScreenplayMcpTools::scenes(&fixture.model).size(), 2);

        const auto text = BusinessLayer::ScreenplayMcpTools::readScreenplay(&fixture.model, 1, 0);
        QVERIFY2(text.contains("--- Scene 1"), qPrintable(text));
        QVERIFY2(text.contains("--- Scene 2"), qPrintable(text));
        QVERIFY(text.contains(QString::fromUtf8("NỘI. NHÀ - NGÀY")));
        QVERIFY(text.contains(QString::fromUtf8("KHA\n(thì thầm)\nChào em.")));

        const auto second = BusinessLayer::ScreenplayMcpTools::readScreenplay(&fixture.model, 2, 2);
        QVERIFY(!second.contains("--- Scene 1"));
        QVERIFY(second.contains(QString::fromUtf8("NGOẠI. SÂN - ĐÊM")));
    }

    void mcpSceneFountainImportsBackTheSame()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        const auto before = fixture.sceneTexts();
        const auto result
            = BusinessLayer::ScreenplayMcpTools::replaceScenes(&fixture.model, 1, 2,
                                                               before.join("\n\n"));
        QVERIFY2(!result.isError, qPrintable(result.text));
        QCOMPARE(fixture.sceneTexts(), before);
    }

    void mcpSceneEndingWithATransitionImportsBackTheSame()
    {
        ScreenplayFixture fixture(QString::fromUtf8("INT. NHÀ - NGÀY\n\n"
                                                    "KHA\n"
                                                    "Chào em.\n\n"
                                                    "CUT TO:\n\n"
                                                    "EXT. SÂN - ĐÊM\n\n"
                                                    "!CUT TO:\n\n"
                                                    "Mưa rơi.\n\n"
                                                    "CUT TO:\n"));
        using BusinessLayer::ScreenplayMcpTools::replaceScenes;
        const auto before = fixture.sceneTexts();
        QCOMPARE(before.size(), 2);
        for (const auto& text : before) {
            QVERIFY2(text.endsWith("\n\nCUT TO:"), qPrintable(text));
        }

        //
        // One by one, then both at once
        //
        for (int position = 1; position <= before.size(); ++position) {
            const auto result
                = replaceScenes(&fixture.model, position, position, before.at(position - 1));
            QVERIFY2(!result.isError, qPrintable(result.text));
        }
        QCOMPARE(fixture.sceneTexts(), before);
        const auto result = replaceScenes(&fixture.model, 1, 2, before.join("\n\n"));
        QVERIFY2(!result.isError, qPrintable(result.text));
        QCOMPARE(fixture.sceneTexts(), before);
    }

    void mcpLastLineOfInsertedScenesKeepsItsType()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        using BusinessLayer::ScreenplayMcpTools::insertScenes;

        auto result = insertScenes(&fixture.model, 2,
                                   QString::fromUtf8("NỘI. XE - SÁNG\n\nXe chạy.\n\nCUT TO:"));
        QVERIFY2(!result.isError, qPrintable(result.text));
        QCOMPARE(fixture.sceneTexts().last(),
                 QString::fromUtf8(".NỘI. XE - SÁNG\n\nXe chạy.\n\nCUT TO:"));

        //
        // A heading without text under it is still a scene
        //
        const QStringList headings
            = { QString::fromUtf8("INT. BẾP - NGÀY"), QString::fromUtf8("EXT. VƯỜN - NGÀY") };
        result = insertScenes(&fixture.model, 3, headings.join("\n\n"));
        QVERIFY2(!result.isError, qPrintable(result.text));
        QCOMPARE(fixture.sceneTexts().mid(3), headings);
    }

    void mcpReplaceTextKeepsTheRestOfTheScene()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        using BusinessLayer::ScreenplayMcpTools::replaceText;

        auto result = replaceText(&fixture.model, QString::fromUtf8("Mưa rơi."), QString::fromUtf8("Nắng."));
        QVERIFY(result.isError);
        QVERIFY2(result.text.contains("2 times"), qPrintable(result.text));
        QVERIFY(replaceText(&fixture.model, QString::fromUtf8("Tuyết"), QString::fromUtf8("Nắng")).isError);
        QVERIFY(replaceText(&fixture.model, QString::fromUtf8("Mưa\nrơi"), QString::fromUtf8("Nắng")).isError);

        result = replaceText(&fixture.model, QString::fromUtf8("Mưa"), QString::fromUtf8("Nắng"), 2);
        QVERIFY2(!result.isError, qPrintable(result.text));
        result = replaceText(&fixture.model, QString::fromUtf8("Chào"), QString::fromUtf8("Tạm biệt"));
        QVERIFY2(!result.isError, qPrintable(result.text));

        const auto texts = fixture.sceneTexts();
        QVERIFY(texts.at(0).contains(QString::fromUtf8("Mưa rơi.")));
        QVERIFY(texts.at(0).contains(QString::fromUtf8("Tạm biệt em.")));
        QVERIFY(texts.at(1).contains(QString::fromUtf8("Nắng rơi.")));
    }

    void mcpReplaceOneSceneKeepsItsLook()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        using namespace BusinessLayer::ScreenplayMcpTools;
        auto first = scenes(&fixture.model).constFirst();
        first->setColor(Qt::red);
        fixture.model.updateItem(first);

        const auto result = replaceScenes(&fixture.model, 1, 1,
                                          QString::fromUtf8("NỘI. NHÀ - TỐI\n\nGió thổi."));
        QVERIFY2(!result.isError, qPrintable(result.text));
        const auto after = scenes(&fixture.model);
        QCOMPARE(after.size(), 2);
        QCOMPARE(after.constFirst(), first);
        QCOMPARE(after.constFirst()->color(), QColor(Qt::red));
        QVERIFY(sceneToFountain(first).contains(QString::fromUtf8("NHÀ - TỐI")));
        QVERIFY(sceneToFountain(first).contains(QString::fromUtf8("Gió thổi.")));
        QVERIFY(!sceneToFountain(first).contains("KHA"));
    }

    void mcpScenesAreInsertedReplacedAndRemoved()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        using namespace BusinessLayer::ScreenplayMcpTools;

        auto result = insertScenes(&fixture.model, 0, QString::fromUtf8("NỘI. XE - SÁNG\n\nXe chạy."));
        QVERIFY2(!result.isError, qPrintable(result.text));
        result = insertScenes(&fixture.model, 3, QString::fromUtf8("NGOẠI. ĐƯỜNG - ĐÊM\n\nHết."));
        QVERIFY2(!result.isError, qPrintable(result.text));
        auto texts = fixture.sceneTexts();
        QCOMPARE(texts.size(), 4);
        QVERIFY(texts.at(0).contains(QString::fromUtf8("XE - SÁNG")));
        QVERIFY(texts.at(3).contains(QString::fromUtf8("ĐƯỜNG - ĐÊM")));

        //
        // Two scenes into three, then removed
        //
        result = replaceScenes(&fixture.model, 2, 3,
                               QString::fromUtf8("NỘI. A - NGÀY\n\nA.\n\nNỘI. B - NGÀY\n\nB.\n\n"
                                                 "NỘI. C - NGÀY\n\nC."));
        QVERIFY2(!result.isError, qPrintable(result.text));
        texts = fixture.sceneTexts();
        QCOMPARE(texts.size(), 5);
        QVERIFY(texts.at(1).contains(QString::fromUtf8("A - NGÀY")));
        QVERIFY(texts.at(3).contains(QString::fromUtf8("C - NGÀY")));

        result = replaceScenes(&fixture.model, 2, 4, {});
        QVERIFY2(!result.isError, qPrintable(result.text));
        QCOMPARE(fixture.sceneTexts().size(), 2);

        //
        // What the tools refuse
        //
        QVERIFY(replaceScenes(&fixture.model, 1, 2, {}).isError);
        QVERIFY(replaceScenes(&fixture.model, 2, 3, "INT. X - DAY\n\nX.").isError);
        QVERIFY(insertScenes(&fixture.model, 0, "Just an action without a heading.").isError);
        QVERIFY(insertScenes(&fixture.model, 0, "# Act\n\nINT. X - DAY\n\nX.").isError);
        QCOMPARE(fixture.sceneTexts().size(), 2);
    }

    void mcpEditIsOneUndoStep()
    {
        ScreenplayFixture fixture(QString::fromUtf8(kTwoScenes));
        QTest::qWait(600);
        QSignalSpy changes(&fixture.model, &BusinessLayer::AbstractModel::contentsChanged);

        const auto result = BusinessLayer::ScreenplayMcpTools::replaceScenes(
            &fixture.model, 1, 2,
            QString::fromUtf8("NỘI. A - NGÀY\n\nA.\n\nNỘI. B - NGÀY\n\nB.\n\nNỘI. C - NGÀY\n\nC."));
        QVERIFY2(!result.isError, qPrintable(result.text));
        QTRY_COMPARE_WITH_TIMEOUT(changes.size(), 1, 3000);
        QTest::qWait(600);
        QCOMPARE(changes.size(), 1);
    }

    void mcpSynopsisIsPlainText()
    {
        std::unique_ptr<Domain::DocumentObject> document(Domain::ObjectsBuilder::createDocument(
            {}, QUuid::createUuid(), Domain::DocumentObjectType::SimpleText, {}, {}));
        BusinessLayer::SimpleTextModel model;
        model.setDocument(document.get());

        BusinessLayer::ScreenplayMcpTools::setPlainText(&model, QString::fromUtf8("Một.\n\nHai."));
        QCOMPARE(BusinessLayer::ScreenplayMcpTools::plainText(&model),
                 QString::fromUtf8("Một.\n\nHai."));
        BusinessLayer::ScreenplayMcpTools::setPlainText(&model, "Ba.");
        QCOMPARE(BusinessLayer::ScreenplayMcpTools::plainText(&model), QString("Ba."));
    }

    void mcpProtocolAnswersMessages()
    {
        const auto protocol = testProtocol();

        auto reply = protocol.handleMessage(
            { { "jsonrpc", "2.0" },
              { "id", 1 },
              { "method", "initialize" },
              { "params", QJsonObject{ { "protocolVersion", "2025-06-18" } } } });
        auto result = reply.value("result").toObject();
        QCOMPARE(reply.value("id").toInt(), 1);
        QCOMPARE(result.value("protocolVersion").toString(), QString("2025-06-18"));
        QVERIFY(result.value("capabilities").toObject().contains("tools"));
        QCOMPARE(result.value("serverInfo").toObject().value("name").toString(),
                 QString("jenny-script"));
        QCOMPARE(result.value("instructions").toString(), QString("Read first."));
        QCOMPARE(BusinessLayer::McpProtocol::negotiatedVersion("1999-01-01"),
                 QString("2025-11-25"));

        QVERIFY(protocol.handleMessage({ { "jsonrpc", "2.0" }, { "method", "notifications/initialized" } })
                    .isEmpty());

        reply = protocol.handleMessage({ { "jsonrpc", "2.0" }, { "id", "a" }, { "method", "tools/list" } });
        const auto tools = reply.value("result").toObject().value("tools").toArray();
        QCOMPARE(tools.size(), 12);
        for (const auto& tool : tools) {
            const auto object = tool.toObject();
            QVERIFY(!object.value("name").toString().isEmpty());
            QCOMPARE(object.value("inputSchema").toObject().value("type").toString(),
                     QString("object"));
        }

        reply = protocol.handleMessage(
            { { "jsonrpc", "2.0" },
              { "id", 2 },
              { "method", "tools/call" },
              { "params", QJsonObject{ { "name", "replace_text" },
                                       { "arguments", QJsonObject{ { "x", "y" } } } } } });
        result = reply.value("result").toObject();
        QCOMPARE(result.value("isError").toBool(), true);
        QCOMPARE(result.value("content").toArray().at(0).toObject().value("text").toString(),
                 QString("replace_text:y"));

        reply = protocol.handleMessage(
            { { "jsonrpc", "2.0" },
              { "id", 3 },
              { "method", "tools/call" },
              { "params", QJsonObject{ { "name", "format_disk" } } } });
        QCOMPARE(reply.value("error").toObject().value("code").toInt(), -32602);
        reply = protocol.handleMessage({ { "jsonrpc", "2.0" }, { "id", 4 }, { "method", "resources/list" } });
        QCOMPARE(reply.value("error").toObject().value("code").toInt(), -32601);
    }

    void mcpHttpRequestsAreChecked()
    {
        const auto protocol = testProtocol();
        const QByteArray ping = R"({"jsonrpc":"2.0","id":7,"method":"ping"})";

        auto response = protocol.handleHttp(httpRequest("POST", ping));
        QCOMPARE(response.status, 200);
        QCOMPARE(response.contentType, QByteArray("application/json"));
        QCOMPARE(QJsonDocument::fromJson(response.body).object().value("id").toInt(), 7);

        const QByteArray notification = R"({"jsonrpc":"2.0","method":"notifications/initialized"})";
        QCOMPARE(protocol.handleHttp(httpRequest("POST", notification)).status, 202);
        QCOMPARE(protocol.handleHttp(httpRequest("GET", {})).status, 405);
        QCOMPARE(protocol.handleHttp(httpRequest("POST", "not json")).status, 400);
        QCOMPARE(protocol.handleHttp(httpRequest("POST", ping, "Origin: https://evil.example\r\n"))
                     .status,
                 403);
        QCOMPARE(protocol.handleHttp(httpRequest("POST", ping, "Origin: http://localhost:3000\r\n"))
                     .status,
                 200);

        auto withoutToken = httpRequest("POST", ping);
        withoutToken.headers.remove("authorization");
        QCOMPARE(protocol.handleHttp(withoutToken).status, 401);
        auto wrongToken = httpRequest("POST", ping);
        wrongToken.headers["authorization"] = "Bearer guess";
        QCOMPARE(protocol.handleHttp(wrongToken).status, 401);
        auto otherPath = httpRequest("POST", ping);
        otherPath.path = "/";
        QCOMPARE(protocol.handleHttp(otherPath).status, 404);

        const auto bytes = response.toBytes();
        QVERIFY(bytes.startsWith("HTTP/1.1 200 OK\r\n"));
        QVERIFY(bytes.contains("Content-Length: " + QByteArray::number(response.body.size())));
    }

    void mcpHttpRequestsAreSplitFromTheStream()
    {
        const QByteArray first = "POST /mcp?x=1 HTTP/1.1\r\nContent-Length: 2\r\n"
                                 "Authorization: Bearer t\r\n\r\n{}";
        const QByteArray second = "GET /mcp HTTP/1.1\r\n\r\n";

        auto request = BusinessLayer::parseMcpHttpRequest(first.left(10));
        QCOMPARE(request.state, BusinessLayer::McpHttpRequest::State::Incomplete);
        request = BusinessLayer::parseMcpHttpRequest(first.left(first.size() - 1));
        QCOMPARE(request.state, BusinessLayer::McpHttpRequest::State::Incomplete);

        request = BusinessLayer::parseMcpHttpRequest(first + second);
        QCOMPARE(request.state, BusinessLayer::McpHttpRequest::State::Complete);
        QCOMPARE(request.method, QByteArray("POST"));
        QCOMPARE(request.path, QByteArray("/mcp"));
        QCOMPARE(request.body, QByteArray("{}"));
        QCOMPARE(request.headers.value("authorization"), QByteArray("Bearer t"));
        QCOMPARE(request.size, first.size());

        request = BusinessLayer::parseMcpHttpRequest((first + second).mid(request.size));
        QCOMPARE(request.state, BusinessLayer::McpHttpRequest::State::Complete);
        QCOMPARE(request.method, QByteArray("GET"));

        QCOMPARE(BusinessLayer::parseMcpHttpRequest("hello\r\n\r\n").state,
                 BusinessLayer::McpHttpRequest::State::Bad);
        QCOMPARE(BusinessLayer::parseMcpHttpRequest(
                     "POST /mcp HTTP/1.1\r\nContent-Length: 999999999\r\n\r\n")
                     .state,
                 BusinessLayer::McpHttpRequest::State::Bad);
        QCOMPARE(BusinessLayer::parseMcpHttpRequest(
                     "POST /mcp HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n")
                     .state,
                 BusinessLayer::McpHttpRequest::State::Bad);
    }

    void mcpClaudeSetupCarriesTheToken()
    {
        QCOMPARE(BusinessLayer::claudeCodeCommand(47813, "abc"),
                 QString("claude mcp add --transport http --scope user jenny-script "
                         "http://127.0.0.1:47813/mcp --header \"Authorization: Bearer abc\""));

        auto bundle = BusinessLayer::claudeDesktopBundle(
            "0.8.4-jenny.12", 47813, "abc", BusinessLayer::ScreenplayMcpTools::toolDefinitions());
        QBuffer buffer(&bundle);
        buffer.open(QIODevice::ReadOnly);
        QtZipReader zip(&buffer);
        const auto manifest = QJsonDocument::fromJson(zip.fileData("manifest.json")).object();
        QCOMPARE(manifest.value("manifest_version").toString(), QString("0.3"));
        QCOMPARE(manifest.value("version").toString(), QString("0.8.4-jenny.12"));
        const auto config = manifest.value("server").toObject().value("mcp_config").toObject();
        QCOMPARE(config.value("command").toString(), QString("node"));
        QCOMPARE(config.value("args").toArray().at(0).toString(),
                 QString("${__dirname}/server/index.js"));
        QCOMPARE(config.value("env").toObject().value("JENNY_SCRIPT_TOKEN").toString(),
                 QString("abc"));
        QCOMPARE(manifest.value("tools").toArray().size(), 12);

        const auto script = QString::fromUtf8(zip.fileData("server/index.js"));
        QVERIFY(script.contains("const TOOLS = [{"));
        QVERIFY(script.contains("'47813'"));
        QVERIFY(!script.contains("%TOOLS%"));
        QVERIFY(!script.contains("%PORT%"));
    }


    void fountainExportWritesSceneNumbers()
    {
        //
        // An imported screenplay as the content of a screenplay document
        //
        BusinessLayer::ScreenplayFountainImporter importer;
        const auto content = importer
                                 .screenplayText(QString::fromUtf8("\nINT. HOUSE - DAY\n\n"
                                                                   "Rain.\n\n"
                                                                   "NỘI. NHÀ - NGÀY\n\n"
                                                                   "Mưa."))
                                 .text.toUtf8();
        std::unique_ptr<Domain::DocumentObject> data(Domain::ObjectsBuilder::createDocument(
            {}, QUuid::createUuid(), Domain::DocumentObjectType::ScreenplayText, content, {}));
        BusinessLayer::ScreenplayInformationModel information;
        BusinessLayer::ScreenplayDictionariesModel dictionaries;
        BusinessLayer::ScreenplayTextModel model;
        model.setInformationModel(&information);
        model.setDictionariesModel(&dictionaries);
        model.setDocument(data.get());

        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        BusinessLayer::ScreenplayExportOptions options;
        options.filePath = directory.filePath("screenplay.fountain");
        options.fileFormat = BusinessLayer::ExportFileFormat::Fountain;
        options.templateId = information.templateId();
        options.includeTitlePage = false;
        options.showScenesNumbers = true;
        const BusinessLayer::ScreenplayFountainExporter fountainExporter;
        const BusinessLayer::AbstractMarkdownExporter& exporter = fountainExporter;
        exporter.exportTo(&model, options);

        QFile file(options.filePath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto lines = QString::fromUtf8(file.readAll()).split('\n');
        //
        // A heading starting with INT and one Fountain doesn't know, which gets a dot
        //
        auto lineOf = [&lines](const QString& _heading) {
            for (const auto& line : lines) {
                if (line.contains(_heading)) {
                    return line.trimmed();
                }
            }
            return QString();
        };
        const QRegularExpression first(QString::fromUtf8("^INT\\. HOUSE - DAY #1\\.?#$"));
        const QRegularExpression second(QString::fromUtf8("^\\.NỘI\\. NHÀ - NGÀY #2\\.?#$"));
        QVERIFY2(first.match(lineOf("HOUSE")).hasMatch(), qPrintable(lineOf("HOUSE")));
        QVERIFY2(second.match(lineOf(QString::fromUtf8("NHÀ"))).hasMatch(),
                 qPrintable(lineOf(QString::fromUtf8("NHÀ"))));
    }

    void docxFontsAreReplacedInRunsAndStyles()
    {
        QByteArray xml(
            R"(<w:style><w:rPr><w:rFonts w:ascii="Courier Vietnamese" w:hAnsi="Courier Vietnamese" )"
            R"(w:cs="Courier Vietnamese"/></w:rPr></w:style><w:r><w:rPr><w:rFonts )"
            R"(w:ascii="Courier Prime" w:hAnsi="Courier Prime"/><w:sz w:val="24"/></w:rPr>)"
            R"(<w:t>w:ascii="Courier Prime"</w:t></w:r>)"
            R"(<w:rFonts w:asciiTheme="minorHAnsi" w:eastAsiaTheme="minorEastAsia"/>)");
        QCOMPARE(BusinessLayer::replaceDocxXmlFonts(xml, "Courier New"), 5);
        QVERIFY(!xml.contains("\"Courier Vietnamese\""));
        QCOMPARE(xml.count("\"Courier New\""), 5);
        //
        // Text, sizes and theme fonts stay
        //
        QVERIFY(xml.contains(R"(<w:t>w:ascii="Courier Prime"</w:t>)"));
        QVERIFY(xml.contains(R"(<w:sz w:val="24"/>)"));
        QVERIFY(xml.contains(R"(w:asciiTheme="minorHAnsi" w:eastAsiaTheme="minorEastAsia")"));

        QByteArray noFonts("<w:p><w:t>Coppa</w:t></w:p>");
        QCOMPARE(BusinessLayer::replaceDocxXmlFonts(noFonts, "Courier New"), 0);
        QCOMPARE(noFonts, QByteArray("<w:p><w:t>Coppa</w:t></w:p>"));
    }

    void docxFontsAreReplacedInTheFile()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("screenplay.docx");
        const QByteArray image("PNG w:rFonts w:ascii=\"Courier Vietnamese\"");
        {
            QtZipWriter zip(path);
            zip.addFile("[Content_Types].xml", "<Types/>");
            zip.addFile("word/document.xml",
                        QString::fromUtf8(R"(<w:r><w:rPr><w:rFonts w:ascii="Courier Vietnamese" )"
                                          R"(w:hAnsi="Courier Vietnamese"/></w:rPr>)"
                                          R"(<w:t>Tiếng Việt</w:t></w:r>)")
                            .toUtf8());
            zip.addFile("word/media/image.png", image);
            zip.close();
        }

        QVERIFY(BusinessLayer::replaceDocxFonts(path, "Courier New"));

        QtZipReader zip(path);
        QCOMPARE(zip.fileData("[Content_Types].xml"), QByteArray("<Types/>"));
        QCOMPARE(zip.fileData("word/media/image.png"), image);
        const auto document = QString::fromUtf8(zip.fileData("word/document.xml"));
        QVERIFY(document.contains(R"(w:ascii="Courier New" w:hAnsi="Courier New")"));
        QVERIFY(!document.contains("Courier Vietnamese"));
        QVERIFY(document.contains(QString::fromUtf8("<w:t>Tiếng Việt</w:t>")));
    }

    void docxFontsLeaveAnUnreadableFileAlone()
    {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        const auto path = directory.filePath("broken.docx");
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("not a zip file");
        }

        QVERIFY(!BusinessLayer::replaceDocxFonts(path, "Courier New"));

        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("not a zip file"));
    }

    void googleDocUpdateChangesOnlyTheEditedWord()
    {
        const auto current = docContent({
            { "1 NỘI. NHÀ COPPA - NGÀY", 0 },
            { "Coppa nhìn ra cửa sổ.", 0 },
            { "COPPA", 158 },
            { "Trời mưa rồi.", 72 },
        });
        auto target = current;
        target.paragraphs[3].text = "Trời nắng rồi.";
        target.paragraphs[3].runs = { { 14, courier() } };

        const auto update = BusinessLayer::googleDocUpdate(current, target);
        const auto applied = applyRequests(current, update.requests);
        QVERIFY2(applied.error.isEmpty(), qPrintable(applied.error));
        QCOMPARE(applied.body, target.text() + "\n");
        //
        // "mưa" goes, "nắng" comes, the rest of the Doc and its comments stay
        //
        QCOMPARE(applied.deleted, 3);
        QCOMPARE(applied.inserted, 4);
        QCOMPARE(applied.paragraphStyles, 1);
        QCOMPARE(applied.textStyles, 1);
        QCOMPARE(update.restyledParagraphs, 0);

        QVERIFY(BusinessLayer::googleDocUpdate(current, current).isEmpty());
    }

    void googleDocUpdateAddsAndRemovesParagraphs_data()
    {
        QTest::addColumn<QStringList>("current");
        QTest::addColumn<QStringList>("target");

        const QStringList scene = { "1 NỘI. NHÀ - NGÀY", "Coppa vào.", "COPPA", "Chào." };
        QTest::newRow("added at the end") << scene << (scene + QStringList{ "Buro vào." });
        QTest::newRow("added at the start") << scene << (QStringList{ "TRƯỚC ĐÓ" } + scene);
        QTest::newRow("added in the middle")
            << scene << QStringList{ "1 NỘI. NHÀ - NGÀY", "Coppa vào.", "", "COPPA", "Chào." };
        QTest::newRow("removed at the end") << scene << scene.mid(0, 2);
        QTest::newRow("removed at the start") << scene << scene.mid(1);
        QTest::newRow("removed in the middle")
            << scene << QStringList{ "1 NỘI. NHÀ - NGÀY", "COPPA", "Chào." };
        QTest::newRow("split") << scene
                               << QStringList{ "1 NỘI. NHÀ - NGÀY", "Coppa", "vào.", "COPPA",
                                               "Chào." };
        QTest::newRow("joined") << scene
                                << QStringList{ "1 NỘI. NHÀ - NGÀY", "Coppa vào. COPPA", "Chào." };
        QTest::newRow("all new") << scene << QStringList{ "Khác hẳn.", "Hoàn toàn." };
        QTest::newRow("emptied") << scene << QStringList{};
        QTest::newRow("from empty") << QStringList{ "" } << scene;
        QTest::newRow("empty last paragraph")
            << (scene + QStringList{ "" }) << scene;
        QTest::newRow("emoji") << QStringList{ "Coppa 😀 cười." }
                               << QStringList{ "Coppa 😁 cười." };
        QTest::newRow("line break") << QStringList{ "Coppa\vBuro" }
                                    << QStringList{ "Coppa\vBuro\vPipo" };
    }

    void googleDocUpdateAddsAndRemovesParagraphs()
    {
        QFETCH(QStringList, current);
        QFETCH(QStringList, target);

        const auto currentDoc = docContent(current);
        const auto targetDoc = docContent(target);
        const auto update = BusinessLayer::googleDocUpdate(currentDoc, targetDoc);
        const auto applied = applyRequests(currentDoc, update.requests);
        QVERIFY2(applied.error.isEmpty(), qPrintable(applied.error));
        QCOMPARE(applied.body, (target.isEmpty() ? QString() : target.join('\n')) + "\n");
    }

    void googleDocUpdateRestylesAParagraphOfAnotherType()
    {
        const auto current = docContent({
            { "COPPA", 158 },
            { "Xin chào.", 72 },
            { "BURO", 158 },
            { "Chào.", 72 },
        });
        auto target = current;
        //
        // "BURO" became an action, its text is the same
        //
        target.paragraphs[2].style.indentStart = 0;
        target.paragraphs[2].style.indentFirstLine = 0;

        const auto update = BusinessLayer::googleDocUpdate(current, target);
        const auto applied = applyRequests(current, update.requests);
        QVERIFY2(applied.error.isEmpty(), qPrintable(applied.error));
        QCOMPARE(applied.deleted + applied.inserted, 0);
        QCOMPARE(applied.paragraphStyles, 1);
        QCOMPARE(update.restyledParagraphs, 1);
        const auto request = applied.paragraphStyleRequests.constFirst();
        QCOMPARE(request["range"].toObject()["startIndex"].toInt(), 17);
        QCOMPARE(request["range"].toObject()["endIndex"].toInt(), 22);
        QCOMPARE(request["paragraphStyle"].toObject()["indentStart"].toObject()["magnitude"].toDouble(),
                 0.0);
    }

    void googleDocUpdateUsesTheLookOfTheDoc()
    {
        //
        // Google Docs added space above the characters on import, a new character gets it too
        //
        auto current = docContent({ { "COPPA", 158 }, { "Xin chào.", 72 } });
        current.paragraphs[0].style.spaceAbove = 12;
        auto target = docContent({ { "COPPA", 158 }, { "Xin chào.", 72 }, { "BURO", 158 } });

        const auto update = BusinessLayer::googleDocUpdate(current, target);
        const auto applied = applyRequests(current, update.requests);
        QVERIFY2(applied.error.isEmpty(), qPrintable(applied.error));
        QCOMPARE(applied.body, target.text() + "\n");
        QCOMPARE(update.restyledParagraphs, 0);
        bool isFound = false;
        for (const auto& request : applied.paragraphStyleRequests) {
            if (request["range"].toObject()["startIndex"].toInt() == 17) {
                isFound = true;
                QCOMPARE(request["paragraphStyle"]
                             .toObject()["spaceAbove"]
                             .toObject()["magnitude"]
                             .toDouble(),
                         12.0);
            }
        }
        QVERIFY(isFound);
    }

    void googleDocContentIsReadFromTheDocument()
    {
        const auto document = QJsonDocument::fromJson(QString::fromUtf8(R"({
            "revisionId": "rev-1",
            "namedStyles": { "styles": [ {
                "namedStyleType": "NORMAL_TEXT",
                "paragraphStyle": { "lineSpacing": 115, "alignment": "START" },
                "textStyle": { "weightedFontFamily": { "fontFamily": "Arial" },
                               "fontSize": { "magnitude": 11, "unit": "PT" } } } ] },
            "body": { "content": [
                { "endIndex": 1, "sectionBreak": {} },
                { "startIndex": 1, "endIndex": 10, "paragraph": {
                    "paragraphStyle": { "namedStyleType": "NORMAL_TEXT",
                        "indentStart": { "magnitude": 72, "unit": "PT" },
                        "shading": { "backgroundColor": { "color": { "rgbColor":
                            { "red": 0.878, "green": 0.878, "blue": 0.878 } } } } },
                    "elements": [
                        { "startIndex": 1, "endIndex": 7, "textRun": { "content": "Coppa ",
                            "textStyle": { "weightedFontFamily": { "fontFamily": "Courier New" },
                                           "fontSize": { "magnitude": 12, "unit": "PT" } } } },
                        { "startIndex": 7, "endIndex": 10, "textRun": { "content": "ơi\n",
                            "textStyle": { "bold": true,
                                           "weightedFontFamily": { "fontFamily": "Courier New" },
                                           "fontSize": { "magnitude": 12, "unit": "PT" } } } } ] } },
                { "startIndex": 10, "endIndex": 11, "paragraph": {
                    "paragraphStyle": { "namedStyleType": "NORMAL_TEXT" },
                    "elements": [ { "startIndex": 10, "endIndex": 11,
                                    "textRun": { "content": "\n", "textStyle": {} } } ] } } ] }
        })")
                                                          .toUtf8())
                                  .object();
        const auto content = BusinessLayer::googleDocContentFromJson(document);
        QVERIFY(content.isValid());
        QCOMPARE(content.revisionId, QString("rev-1"));
        QCOMPARE(content.paragraphs.size(), 2);
        QCOMPARE(content.text(), QString("Coppa ơi\n"));
        const auto& first = content.paragraphs.constFirst();
        QCOMPARE(first.style.indentStart, 72.0);
        QCOMPARE(first.style.lineSpacing, 115.0);
        QVERIFY(first.style.shading.isValid());
        QCOMPARE(first.runs.size(), 2);
        QCOMPARE(first.runs[0].length, 6);
        QVERIFY(!first.runs[0].style.bold);
        QCOMPARE(first.runs[1].length, 2);
        QVERIFY(first.runs[1].style.bold);
        QCOMPARE(first.runs[1].style.fontFamily, QString("Courier New"));
        QVERIFY(content.paragraphs[1].runs.isEmpty());

        auto withTable = document;
        auto body = withTable["body"].toObject();
        auto elements = body["content"].toArray();
        elements.append(QJsonObject{ { "startIndex", 11 }, { "endIndex", 20 },
                                     { "table", QJsonObject{} } });
        body["content"] = elements;
        withTable["body"] = body;
        QCOMPARE(BusinessLayer::googleDocContentFromJson(withTable).problem,
                 GoogleDocContent::Problem::Table);

        const auto suggestion = QJsonDocument::fromJson(R"({ "body": { "content": [
            { "endIndex": 1, "sectionBreak": {} },
            { "startIndex": 1, "endIndex": 3, "paragraph": { "elements": [
                { "textRun": { "content": "A\n", "suggestedInsertionIds": [ "s1" ] } } ] } } ] } })")
                                    .object();
        QCOMPARE(BusinessLayer::googleDocContentFromJson(suggestion).problem,
                 GoogleDocContent::Problem::Suggestion);

        const auto image = QJsonDocument::fromJson(R"({ "body": { "content": [
            { "endIndex": 1, "sectionBreak": {} },
            { "startIndex": 1, "endIndex": 3, "paragraph": { "elements": [
                { "inlineObjectElement": { "inlineObjectId": "i1" } },
                { "textRun": { "content": "\n" } } ] } } ] } })")
                               .object();
        QCOMPARE(BusinessLayer::googleDocContentFromJson(image).problem,
                 GoogleDocContent::Problem::Object);
    }

    void googleDocContentIsReadFromTheDocx()
    {
        const QString styles = QString::fromUtf8(
            R"(<w:docDefaults><w:rPrDefault><w:rPr><w:sz w:val="22"/></w:rPr></w:rPrDefault>)"
            R"(<w:pPrDefault><w:pPr><w:spacing w:after="200" w:line="276" w:lineRule="auto"/>)"
            R"(</w:pPr></w:pPrDefault></w:docDefaults>)"
            R"(<w:style w:type="paragraph" w:styleId="SCENE_HEADING"><w:pPr>)"
            R"(<w:ind w:left="0" w:right="0" w:firstLine="0"/>)"
            R"(<w:spacing w:before="240" w:after="0" w:line="240" w:lineRule="auto"/>)"
            R"(<w:jc w:val="left"/></w:pPr><w:rPr><w:rFonts w:ascii="Courier New" )"
            R"(w:hAnsi="Courier New"/><w:sz w:val="24"/><w:b/><w:bCs/><w:caps w:val="true"/>)"
            R"(</w:rPr></w:style>)"
            R"(<w:style w:type="paragraph" w:styleId="CHARACTER"><w:pPr>)"
            R"(<w:ind w:left="3168" w:right="0" w:firstLine="0"/>)"
            R"(<w:spacing w:before="240" w:after="0" w:line="240" w:lineRule="auto"/></w:pPr>)"
            R"(<w:rPr><w:rFonts w:ascii="Courier New" w:hAnsi="Courier New"/><w:sz w:val="24"/>)"
            R"(</w:rPr></w:style>)");
        const QString body = QString::fromUtf8(
            R"(<w:p><w:pPr><w:pStyle w:val="SCENE_HEADING"/><w:spacing w:before="0"/>)"
            R"(<w:ind w:left="0" w:right="0" w:hanging="360"/>)"
            R"(<w:shd w:val="clear" w:color="auto" w:fill="E0E0E0"/><w:rPr/></w:pPr>)"
            R"(<w:r><w:t xml:space="preserve">1 </w:t></w:r>)"
            R"(<w:r><w:t xml:space="preserve">NỘI. NHÀ - NGÀY</w:t></w:r></w:p>)"
            R"(<w:p><w:pPr><w:pStyle w:val="CHARACTER"/><w:rPr/></w:pPr>)"
            R"(<w:r><w:t xml:space="preserve">COPPA</w:t></w:r></w:p>)"
            R"(<w:p><w:pPr><w:pStyle w:val="CHARACTER"/><w:rPr/></w:pPr><w:t></w:t></w:p>)"
            R"(<w:p><w:pPr><w:pStyle w:val="CHARACTER"/><w:rPr/></w:pPr>)"
            R"(<w:r><w:rPr><w:i/></w:rPr><w:t xml:space="preserve">A</w:t><w:br/>)"
            R"(<w:t xml:space="preserve">B</w:t></w:r></w:p>)");

        const auto content = BusinessLayer::googleDocContentFromDocx(docxOf(body, styles));
        QVERIFY(content.isValid());
        QCOMPARE(content.paragraphs.size(), 4);

        const auto& heading = content.paragraphs[0];
        QCOMPARE(heading.text, QString::fromUtf8("1 NỘI. NHÀ - NGÀY"));
        QCOMPARE(heading.style.indentStart, 0.0);
        QCOMPARE(heading.style.indentFirstLine, 0.0);
        QCOMPARE(heading.style.spaceAbove, 0.0);
        QCOMPARE(heading.style.lineSpacing, 100.0);
        QCOMPARE(heading.style.shading.name(), QString("#e0e0e0"));
        QCOMPARE(heading.runs.size(), 1);
        QVERIFY(heading.runs[0].style.bold);
        QCOMPARE(heading.runs[0].style.fontFamily, QString("Courier New"));
        QCOMPARE(heading.runs[0].style.fontSize, 12.0);

        const auto& character = content.paragraphs[1];
        QCOMPARE(character.text, QString("COPPA"));
        QCOMPARE(character.style.indentStart, 158.4);
        QCOMPARE(character.style.spaceAbove, 12.0);
        QVERIFY(!character.style.shading.isValid());
        QVERIFY(!character.runs[0].style.bold);

        QVERIFY(content.paragraphs[2].text.isEmpty());
        QVERIFY(content.paragraphs[2].runs.isEmpty());

        QCOMPARE(content.paragraphs[3].text, QString("A\vB"));
        QVERIFY(content.paragraphs[3].runs[0].style.italic);

        const auto withTable = BusinessLayer::googleDocContentFromDocx(
            docxOf("<w:tbl><w:tr><w:tc><w:p/></w:tc></w:tr></w:tbl>", styles));
        QCOMPARE(withTable.problem, GoogleDocContent::Problem::Table);
        QCOMPARE(BusinessLayer::googleDocContentFromDocx("not a zip").problem,
                 GoogleDocContent::Problem::Unreadable);
    }

    void dossierLeavesOutEmptySections()
    {
        using BusinessLayer::screenplayDossierHtml;
        QVERIFY(screenplayDossierHtml({}).isEmpty());
        QVERIFY(screenplayDossierHtml({ { "Logline", { { "  ", false } } } }).isEmpty());

        const auto html = QString::fromUtf8(screenplayDossierHtml(
            { { "Empty", {} },
              { "Logline", { { QString::fromUtf8("Cóc mẹ <kiện> cá trê & đàn con"), false } } },
              { "Treatment", { { "SCENE", true }, { QString(), false } } } }));
        QVERIFY(!html.contains("Empty"));
        QVERIFY(html.contains(QString::fromUtf8("Cóc mẹ &lt;kiện&gt; cá trê &amp; đàn con")));
        QVERIFY(html.contains("<b>SCENE</b>"));
        QVERIFY(html.contains("&nbsp;"));
        //
        // A new page for every section but the first one
        //
        QCOMPARE(html.count("page-break-before"), 1);
        QVERIFY(html.indexOf("Logline") < html.indexOf("page-break-before"));
    }

    void googleDocNewParagraphsAreDetected()
    {
        const BusinessLayer::ScreenplayGoogleDocImporter importer;
        const QVector<Paragraph> expected = {
            { "scene_heading", QString::fromUtf8("NGOẠI. RỪNG - ĐÊM") },
            { "action", QString::fromUtf8("Trời mưa.") },
            { "action", QString::fromUtf8("TIẾNG SÉT VANG LÊN") },
            { "character", QString::fromUtf8("CÁ TRÊ (V.O.)") },
            { "parenthetical", QString::fromUtf8("gắt") },
            { "dialogue", QString::fromUtf8("Xéo ngay!") },
            { "transition", QString::fromUtf8("CẮT SANG:") },
            { "scene_heading", QString::fromUtf8("CẢNH 2: BỜ AO") },
            { "transition", QString::fromUtf8("CHUYỂN CẢNH:") },
            { "scene_heading", QString::fromUtf8("BỜ AO - TRƯA") },
        };
        const auto result = importGoogleDoc(
            importer,
            { { QString::fromUtf8("NGOẠI. RỪNG - ĐÊM"), 0 },
              { QString(), 0 },
              { QString::fromUtf8("Trời mưa."), 0 },
              { QString(), 0 },
              { QString::fromUtf8("TIẾNG SÉT VANG LÊN"), 0 },
              { QString(), 0 },
              { QString::fromUtf8("CÁ TRÊ (V.O.)"), kCharacter },
              { QString::fromUtf8("(gắt)"), kParenthetical },
              { QString::fromUtf8("Xéo ngay!"), kDialogue },
              { QString(), 0 },
              { QString::fromUtf8("CẮT SANG:"), -1 },
              { QString(), 0 },
              { QString::fromUtf8("CẢNH 2: BỜ AO"), 0 },
              { QString(), 0 },
              { QString::fromUtf8("CHUYỂN CẢNH:"), 0 },
              { QString(), 0 },
              { QString::fromUtf8("BỜ AO - TRƯA"), 0 } });
        QCOMPARE(result, expected);
    }

    void googleDocSceneNumberIsNotPartOfTheHeading()
    {
        using BusinessLayer::TextParagraphType;
        BusinessLayer::ScreenplayGoogleDocImporter importer;
        importer.addKnownParagraph(QString::fromUtf8("Coppa chán nản."), TextParagraphType::Action);

        const QVector<Paragraph> expected = {
            { "scene_heading", QString::fromUtf8("EXT. THUNG LŨNG RẠP XIẾC - ĐÊM") },
            { "action", QString::fromUtf8("Coppa chán nản.") },
            { "scene_heading", QString::fromUtf8("CẢNH 7: BỜ AO") },
        };
        QCOMPARE(importGoogleDoc(importer,
                                 { { QString::fromUtf8("6. EXT. THUNG LŨNG RẠP XIẾC – ĐÊM"), 0 },
                                   { QString(), 0 },
                                   { QString::fromUtf8("Coppa chán nản."), 0 },
                                   { QString(), 0 },
                                   { QString::fromUtf8("7. CẢNH 7: BỜ AO"), 0 } }),
                 expected);
    }

    void googleDocKnownParagraphsKeepTheirType()
    {
        using BusinessLayer::TextParagraphType;
        BusinessLayer::ScreenplayGoogleDocImporter importer;
        importer.addKnownParagraph(QString::fromUtf8("Bờ ao yên bình"),
                                   TextParagraphType::SceneHeading);
        importer.addKnownParagraph(QString::fromUtf8("NỖI BUỒN"), TextParagraphType::Character);
        importer.addKnownParagraph(QString::fromUtf8("nói nhỏ"), TextParagraphType::Parenthetical);
        importer.addKnownParagraph(QString::fromUtf8("MẸ ƠI!"), TextParagraphType::Dialogue);

        //
        // Somebody cleared the formatting of the Doc: all indents are gone
        //
        const QVector<Paragraph> expected = {
            { "scene_heading", QString::fromUtf8("BỜ AO YÊN BÌNH") },
            { "character", QString::fromUtf8("NỖI BUỒN") },
            { "parenthetical", QString::fromUtf8("nói nhỏ") },
            { "dialogue", QString::fromUtf8("MẸ ƠI!") },
        };
        QCOMPARE(importGoogleDoc(importer,
                                 { { QString::fromUtf8("BỜ AO YÊN BÌNH"), 0 },
                                   { QString::fromUtf8("NỖI BUỒN"), 0 },
                                   { QString::fromUtf8("(nói nhỏ)"), 0 },
                                   { QString::fromUtf8("MẸ ƠI!"), 0 } }),
                 expected);
    }

    void googleDocTextWithTwoTypesIsDetected()
    {
        using BusinessLayer::TextParagraphType;
        BusinessLayer::ScreenplayGoogleDocImporter importer;
        importer.addKnownParagraph(QString::fromUtf8("CÓC MẸ"), TextParagraphType::Action);
        importer.addKnownParagraph(QString::fromUtf8("CÓC MẸ"), TextParagraphType::Character);

        const QVector<Paragraph> expected = {
            { "action", QString::fromUtf8("CÓC MẸ") },
            { "character", QString::fromUtf8("CÓC MẸ") },
            { "dialogue", QString::fromUtf8("Có.") },
        };
        QCOMPARE(importGoogleDoc(importer,
                                 { { QString::fromUtf8("CÓC MẸ"), 0 },
                                   { QString(), 0 },
                                   { QString::fromUtf8("CÓC MẸ"), kCharacter },
                                   { QString::fromUtf8("Có."), kDialogue } }),
                 expected);
    }

    void formatPlainTextDetectsEachLine()
    {
        const auto text = QString::fromUtf8("EXT. ĐƯỜNG ĐÈO – ĐÊM\n"
                                            "Rừng thông đen kịt.\n"
                                            "INT. XE QUANG – ĐÊM\n"
                                            "Anh rút ra một xấp giấy đóng ghim:\n"
                                            "HỢP ĐỒNG BẢO HIỂM NHÂN THỌ.\n"
                                            "Internet trên xe mất sóng.\n"
                                            "QUANG\n"
                                            "   (thì thầm)\n"
                                            "Xin lỗi em...\n"
                                            "Anh chớp mắt. Môi run.\n"
                                            "QUANG (V.O.)\n"
                                            "...xin lỗi con của ba.\n"
                                            "NỘI. QUÁN CÀ PHÊ - NGÀY\n"
                                            "Tối đen.");
        BusinessLayer::ScreenplayFountainImporter importer;
        const auto result = paragraphs(
            importer.screenplayText("\n" + FountainTextNormalizer::formatPlainText(text)).text);

        QCOMPARE(textsOf(result, "scene_heading"),
                 QStringList({ QString::fromUtf8("EXT. ĐƯỜNG ĐÈO – ĐÊM"),
                               QString::fromUtf8("INT. XE QUANG – ĐÊM"),
                               QString::fromUtf8("NỘI. QUÁN CÀ PHÊ - NGÀY") }));
        QCOMPARE(textsOf(result, "character").size(), 2);
        QCOMPARE(textsOf(result, "parenthetical").size(), 1);
        QCOMPARE(textsOf(result, "dialogue"),
                 QStringList({ QString::fromUtf8("Xin lỗi em..."),
                               QString::fromUtf8("...xin lỗi con của ba.") }));
        QVERIFY(textsOf(result, "action").contains(QString::fromUtf8("HỢP ĐỒNG BẢO HIỂM NHÂN THỌ.")));
        QVERIFY(textsOf(result, "action").contains(QString::fromUtf8("Internet trên xe mất sóng.")));
        QVERIFY(textsOf(result, "action").contains(QString::fromUtf8("Anh chớp mắt. Môi run.")));
        QCOMPARE(textsOf(result, "action").size(), 6);
    }
    void formatPlainTextKeepsProperFountain()
    {
        const auto text = QString::fromUtf8("EXT. ĐƯỜNG - ĐÊM\n\n"
                                            "Hai dòng hành động\n"
                                            "được ngắt cứng.\n\n"
                                            "QUANG\n"
                                            "Thoại dòng một\n"
                                            "thoại dòng hai\n\n"
                                            "Tối đen.");
        QCOMPARE(FountainTextNormalizer::formatPlainText(text),
                 FountainTextNormalizer::normalize(text));
    }
    void normalizeLine_data()
    {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("expected");

        auto row = [](const char* _name, const char* _input, const char* _expected) {
            QTest::newRow(_name) << QString::fromUtf8(_input) << QString::fromUtf8(_expected);
        };
        row("number-left", "1 EXT. ĐƯỜNG ĐÈO - ĐÊM", "EXT. ĐƯỜNG ĐÈO - ĐÊM");
        row("number-tab-both-sides", "12A\tINT. XE - ĐANG CHẠY - ĐÊM\t12A",
            "INT. XE - ĐANG CHẠY - ĐÊM");
        row("number-wide-gap-right", "7 EXT. SÂN - NGÀY      7", "EXT. SÂN - NGÀY");
        row("day-number-is-kept", "3 EXT. TRẠI - NGÀY 3", "EXT. TRẠI - NGÀY 3");
        row("int-ext", "4 INT./EXT. XE - ĐÊM", "INT./EXT. XE - ĐÊM");
        row("forced-heading", "5 .PHÒNG KHÁCH", ".PHÒNG KHÁCH");
        row("action-starting-with-number", "3 người bước vào.", "3 người bước vào.");
        row("vietnamese-heading", "NỘI. QUÁN CÀ PHÊ - NGÀY", ".NỘI. QUÁN CÀ PHÊ - NGÀY");
        row("vietnamese-heading-numbered", "2 NGOẠI. SÂN - CHIỀU", ".NGOẠI. SÂN - CHIỀU");
        row("vietnamese-int-ext", "NỘI/NGOẠI. XE - ĐÊM", ".NỘI/NGOẠI. XE - ĐÊM");
        row("word-starting-like-heading", "NỘI dung bức thư rất ngắn.",
            "NỘI dung bức thư rất ngắn.");
        row("ellipsis", "..xin lỗi con của ba.", "..xin lỗi con của ba.");
        row("non-breaking-space", "EXT.\xC2\xA0ĐƯỜNG - ĐÊM", "EXT. ĐƯỜNG - ĐÊM");
    }
    void normalizeLine()
    {
        QFETCH(QString, input);
        QFETCH(QString, expected);
        QCOMPARE(FountainTextNormalizer::normalize(input), expected);
    }

    void normalizeLineBreaks()
    {
        const QString input = QString::fromUtf8("\xEF\xBB\xBFTUẤN\r\nDòng một\x0B"
                                                "Dòng hai\r\n");
        QCOMPARE(FountainTextNormalizer::normalize(input),
                 QString::fromUtf8("TUẤN\nDòng một\nDòng hai\n"));
    }

    void importTextCopiedFromGoogleDocs()
    {
        const QString fountain = QStringLiteral(
            "1 EXT. ĐƯỜNG ĐÈO - ĐÊM\n"
            "\n"
            "Rừng thông đen kịt. Hai đốm đèn pha bò lên dốc.\n"
            "\n"
            "2 INT. XE TUẤN - ĐANG CHẠY - ĐÊM\n"
            "\n"
            "Tuấn lái xe, mắt đỏ hoe.\n"
            "\n"
            "TUẤN\n"
            "(thì thầm)\n"
            "Xin lỗi em...\n"
            "\n"
            "Anh chớp mắt.\n"
            "\n"
            "TUẤN\n"
            "..xin lỗi con.\n"
            "\n"
            "3 NỘI. NHÀ MAI - SÁNG\n"
            "\n"
            "Mai ngồi bên cửa sổ.\n"
            "\n"
            "..Ừ.\n");

        const auto result = import(fountain);

        QCOMPARE(textsOf(result, "scene_heading"),
                 QStringList({ "EXT. ĐƯỜNG ĐÈO - ĐÊM", "INT. XE TUẤN - ĐANG CHẠY - ĐÊM",
                               "NỘI. NHÀ MAI - SÁNG" }));
        QCOMPARE(textsOf(result, "character"), QStringList({ "TUẤN", "TUẤN" }));
        QCOMPARE(textsOf(result, "dialogue"), QStringList({ "Xin lỗi em...", "..xin lỗi con." }));
        QCOMPARE(textsOf(result, "parenthetical").size(), 1);
        QVERIFY(textsOf(result, "parenthetical").constFirst().contains("thì thầm"));
        QVERIFY(textsOf(result, "action").contains("Rừng thông đen kịt. Hai đốm đèn pha bò lên dốc."));
        QVERIFY(textsOf(result, "action").contains("..Ừ."));
    }

    void transitionOnTheLastLineIsRecognized()
    {
        //
        // Pasted and auto formatted text has no line break at the end
        //
        const auto text = QString::fromUtf8("INT. NHÀ - NGÀY\n"
                                            "Mưa rơi.\n"
                                            "CUT TO:\n"
                                            "EXT. SÂN - ĐÊM\n"
                                            "KHA\n"
                                            "Chào em.\n"
                                            "SMASH CUT TO:");
        const auto result = import(FountainTextNormalizer::formatPlainText(text));
        QCOMPARE(textsOf(result, "transition"), QStringList({ "CUT TO:", "SMASH CUT TO:" }));
        QCOMPARE(textsOf(result, "action"), QStringList({ QString::fromUtf8("Mưa rơi.") }));
        QCOMPARE(textsOf(result, "dialogue"), QStringList({ QString::fromUtf8("Chào em.") }));

        //
        // A pasted word that only starts like a heading is not a new scene
        //
        QCOMPARE(import("INTERNET"), QVector<Paragraph>({ { "action", "INTERNET" } }));
    }
};

QTEST_MAIN(FountainImportTest)

#include "tst_fountain_import.moc"

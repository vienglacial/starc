#include <business_layer/export/docx_fonts.h>
#include <business_layer/export/google_doc_sync.h>
#include <business_layer/export/screenplay/screenplay_dossier.h>
#include <business_layer/export/screenplay/screenplay_export_options.h>
#include <business_layer/export/screenplay/screenplay_fountain_exporter.h>
#include <business_layer/import/fountain_text_normalizer.h>
#include <business_layer/import/import_options.h>
#include <business_layer/import/screenplay/screenplay_fountain_importer.h>
#include <business_layer/import/screenplay/screenplay_google_doc_importer.h>
#include <business_layer/model/screenplay/screenplay_dictionaries_model.h>
#include <business_layer/model/screenplay/screenplay_information_model.h>
#include <business_layer/model/screenplay/text/screenplay_text_model.h>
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

} // namespace

class FountainImportTest : public QObject
{
    Q_OBJECT

private slots:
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
};

QTEST_MAIN(FountainImportTest)

#include "tst_fountain_import.moc"

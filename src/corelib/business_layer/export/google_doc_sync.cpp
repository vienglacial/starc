#include "google_doc_sync.h"

#include <qtzip/QtZipReader>

#include <QBuffer>
#include <QHash>
#include <QStringList>
#include <QXmlStreamReader>

#include <algorithm>
#include <cmath>
#include <optional>


namespace BusinessLayer {

namespace {

/**
 * @brief Largest table of the longest common subsequence, 8 MB of memory
 */
constexpr qint64 kMaxLcsCells = 4'000'000;
constexpr qreal kLengthTolerance = 0.6;
const QString kPoint = QStringLiteral("PT");

bool isSameColor(const QColor& _lhs, const QColor& _rhs, const QColor& _default = {})
{
    const auto lhs = _lhs.isValid() ? _lhs : _default;
    const auto rhs = _rhs.isValid() ? _rhs : _default;
    if (!lhs.isValid() || !rhs.isValid()) {
        return lhs.isValid() == rhs.isValid();
    }
    return std::abs(lhs.red() - rhs.red()) <= 2 && std::abs(lhs.green() - rhs.green()) <= 2
        && std::abs(lhs.blue() - rhs.blue()) <= 2;
}

QJsonObject dimension(qreal _points)
{
    return { { "magnitude", _points }, { "unit", kPoint } };
}

QJsonObject optionalColor(const QColor& _color)
{
    return { { "color",
               QJsonObject{ { "rgbColor",
                              QJsonObject{ { "red", _color.redF() },
                                           { "green", _color.greenF() },
                                           { "blue", _color.blueF() } } } } } };
}

/**
 * @brief Color of an OptionalColor, invalid when it is transparent
 */
QColor colorFromJson(const QJsonValue& _optionalColor)
{
    const auto rgb = _optionalColor.toObject().value("color").toObject().value("rgbColor");
    if (!rgb.isObject()) {
        return {};
    }
    const auto object = rgb.toObject();
    return QColor::fromRgbF(object.value("red").toDouble(), object.value("green").toDouble(),
                            object.value("blue").toDouble());
}

QColor colorFromHex(const QString& _value)
{
    if (_value.isEmpty() || _value.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0) {
        return {};
    }
    const QColor color(QLatin1Char('#') + _value);
    return color.isValid() ? color : QColor();
}

qreal magnitude(const QJsonValue& _dimension)
{
    return _dimension.toObject().value("magnitude").toDouble();
}

void applyJson(GoogleDocParagraphStyle& _style, const QJsonObject& _json)
{
    if (_json.contains("indentStart")) {
        _style.indentStart = magnitude(_json.value("indentStart"));
    }
    if (_json.contains("indentEnd")) {
        _style.indentEnd = magnitude(_json.value("indentEnd"));
    }
    if (_json.contains("indentFirstLine")) {
        _style.indentFirstLine = magnitude(_json.value("indentFirstLine"));
    }
    if (_json.contains("spaceAbove")) {
        _style.spaceAbove = magnitude(_json.value("spaceAbove"));
    }
    if (_json.contains("spaceBelow")) {
        _style.spaceBelow = magnitude(_json.value("spaceBelow"));
    }
    if (_json.contains("lineSpacing")) {
        _style.lineSpacing = _json.value("lineSpacing").toDouble();
    }
    if (_json.contains("alignment")) {
        _style.alignment = _json.value("alignment").toString();
    }
    if (_json.contains("shading")) {
        _style.shading = colorFromJson(_json.value("shading").toObject().value("backgroundColor"));
    }
}

void applyJson(GoogleDocTextStyle& _style, const QJsonObject& _json)
{
    if (_json.contains("bold")) {
        _style.bold = _json.value("bold").toBool();
    }
    if (_json.contains("italic")) {
        _style.italic = _json.value("italic").toBool();
    }
    if (_json.contains("underline")) {
        _style.underline = _json.value("underline").toBool();
    }
    if (_json.contains("weightedFontFamily")) {
        _style.fontFamily
            = _json.value("weightedFontFamily").toObject().value("fontFamily").toString();
    }
    if (_json.contains("fontSize")) {
        _style.fontSize = magnitude(_json.value("fontSize"));
    }
    if (_json.contains("foregroundColor")) {
        _style.foreground = colorFromJson(_json.value("foregroundColor"));
    }
    if (_json.contains("backgroundColor")) {
        _style.background = colorFromJson(_json.value("backgroundColor"));
    }
}

void appendRun(QVector<GoogleDocRun>& _runs, int _length, const GoogleDocTextStyle& _style)
{
    if (_length <= 0) {
        return;
    }
    if (!_runs.isEmpty() && _runs.last().style.isSame(_style)) {
        _runs.last().length += _length;
        return;
    }
    _runs.append({ _length, _style });
}


// ****
// DOCX


/**
 * @brief Properties of a style or of a paragraph or run of WordprocessingML, set ones only
 */
struct DocxProperties {
    std::optional<qreal> left;
    std::optional<qreal> right;
    std::optional<qreal> firstLine;
    std::optional<qreal> before;
    std::optional<qreal> after;
    std::optional<qreal> line;
    std::optional<QString> lineRule;
    std::optional<QString> alignment;
    std::optional<QString> shading;

    std::optional<bool> bold;
    std::optional<bool> italic;
    std::optional<bool> underline;
    std::optional<QString> font;
    std::optional<qreal> size;
    std::optional<QString> color;
    std::optional<QString> highlight;

    void merge(const DocxProperties& _other)
    {
        const auto take = [](auto& _value, const auto& _otherValue) {
            if (_otherValue.has_value()) {
                _value = _otherValue;
            }
        };
        take(left, _other.left);
        take(right, _other.right);
        take(firstLine, _other.firstLine);
        take(before, _other.before);
        take(after, _other.after);
        take(line, _other.line);
        take(lineRule, _other.lineRule);
        take(alignment, _other.alignment);
        take(shading, _other.shading);
        take(bold, _other.bold);
        take(italic, _other.italic);
        take(underline, _other.underline);
        take(font, _other.font);
        take(size, _other.size);
        take(color, _other.color);
        take(highlight, _other.highlight);
    }

    GoogleDocParagraphStyle paragraphStyle() const
    {
        GoogleDocParagraphStyle style;
        //
        // Google Docs has no negative indents, the hanging scene number of a heading at the margin
        // starts at the margin there
        //
        const qreal leftTwips = std::max(0.0, left.value_or(0.0));
        style.indentStart = leftTwips / 20.0;
        style.indentEnd = std::max(0.0, right.value_or(0.0)) / 20.0;
        style.indentFirstLine = std::max(0.0, leftTwips + firstLine.value_or(0.0)) / 20.0;
        style.spaceAbove = before.value_or(0.0) / 20.0;
        style.spaceBelow = after.value_or(0.0) / 20.0;
        const auto rule = lineRule.value_or(QStringLiteral("auto"));
        if (line.has_value() && rule == QLatin1String("auto")) {
            style.lineSpacing = std::round(line.value() / 240.0 * 100.0);
        }
        const auto jc = alignment.value_or(QStringLiteral("left"));
        if (jc == QLatin1String("center")) {
            style.alignment = QStringLiteral("CENTER");
        } else if (jc == QLatin1String("right") || jc == QLatin1String("end")) {
            style.alignment = QStringLiteral("END");
        } else if (jc == QLatin1String("both") || jc == QLatin1String("distribute")) {
            style.alignment = QStringLiteral("JUSTIFIED");
        } else {
            style.alignment = QStringLiteral("START");
        }
        style.shading = colorFromHex(shading.value_or(QString()));
        return style;
    }

    GoogleDocTextStyle textStyle() const
    {
        GoogleDocTextStyle style;
        style.bold = bold.value_or(false);
        style.italic = italic.value_or(false);
        style.underline = underline.value_or(false);
        style.fontFamily = font.value_or(QString());
        style.fontSize = size.value_or(0.0);
        style.foreground = colorFromHex(color.value_or(QString()));
        style.background = colorFromHex(highlight.value_or(QString()));
        return style;
    }
};

QString attribute(const QXmlStreamReader& _reader, QLatin1String _name)
{
    for (const auto& attribute : _reader.attributes()) {
        if (attribute.name() == _name) {
            return attribute.value().toString();
        }
    }
    return {};
}

bool hasAttribute(const QXmlStreamReader& _reader, QLatin1String _name)
{
    for (const auto& attribute : _reader.attributes()) {
        if (attribute.name() == _name) {
            return true;
        }
    }
    return false;
}

std::optional<qreal> numberAttribute(const QXmlStreamReader& _reader, QLatin1String _name)
{
    if (!hasAttribute(_reader, _name)) {
        return std::nullopt;
    }
    bool ok = false;
    const auto value = attribute(_reader, _name).toDouble(&ok);
    return ok ? std::optional<qreal>(value) : std::nullopt;
}

/**
 * @brief On/off property, <w:b/> is on, <w:b w:val="0"/> is off
 */
bool toggle(const QXmlStreamReader& _reader)
{
    const auto value = attribute(_reader, QLatin1String("val"));
    return value != QLatin1String("0") && value != QLatin1String("false")
        && value != QLatin1String("off") && value != QLatin1String("none");
}

/**
 * @brief Read the children of a w:pPr or w:rPr element, the reader is left on its end
 * @param _styleId - gets the w:pStyle of a paragraph, when given
 */
DocxProperties readProperties(QXmlStreamReader& _reader, bool _isRun, QString* _styleId = nullptr)
{
    DocxProperties properties;
    const auto elementName = _reader.name().toString();
    while (!_reader.atEnd()) {
        _reader.readNext();
        if (_reader.isEndElement() && _reader.name() == elementName) {
            break;
        }
        if (!_reader.isStartElement()) {
            continue;
        }

        const auto name = _reader.name();
        if (!_isRun && name == QLatin1String("rPr")) {
            //
            // Properties of the paragraph mark
            //
            _reader.skipCurrentElement();
        } else if (!_isRun && name == QLatin1String("pStyle")) {
            if (_styleId != nullptr) {
                *_styleId = attribute(_reader, QLatin1String("val"));
            }
        } else if (!_isRun && name == QLatin1String("ind")) {
            if (const auto value = numberAttribute(_reader, QLatin1String("left"))) {
                properties.left = value;
            } else if (const auto value = numberAttribute(_reader, QLatin1String("start"))) {
                properties.left = value;
            }
            if (const auto value = numberAttribute(_reader, QLatin1String("right"))) {
                properties.right = value;
            } else if (const auto value = numberAttribute(_reader, QLatin1String("end"))) {
                properties.right = value;
            }
            if (const auto value = numberAttribute(_reader, QLatin1String("hanging"))) {
                properties.firstLine = -value.value();
            } else if (const auto value = numberAttribute(_reader, QLatin1String("firstLine"))) {
                properties.firstLine = value;
            }
        } else if (!_isRun && name == QLatin1String("spacing")) {
            if (const auto value = numberAttribute(_reader, QLatin1String("before"))) {
                properties.before = value;
            }
            if (const auto value = numberAttribute(_reader, QLatin1String("after"))) {
                properties.after = value;
            }
            if (const auto value = numberAttribute(_reader, QLatin1String("line"))) {
                properties.line = value;
            }
            if (hasAttribute(_reader, QLatin1String("lineRule"))) {
                properties.lineRule = attribute(_reader, QLatin1String("lineRule"));
            }
        } else if (!_isRun && name == QLatin1String("jc")) {
            properties.alignment = attribute(_reader, QLatin1String("val"));
        } else if (name == QLatin1String("shd")) {
            const auto fill = attribute(_reader, QLatin1String("fill"));
            if (_isRun) {
                properties.highlight = fill;
            } else {
                properties.shading = fill;
            }
        } else if (_isRun && name == QLatin1String("b")) {
            properties.bold = toggle(_reader);
        } else if (_isRun && name == QLatin1String("i")) {
            properties.italic = toggle(_reader);
        } else if (_isRun && name == QLatin1String("u")) {
            properties.underline = toggle(_reader);
        } else if (_isRun && name == QLatin1String("rFonts")) {
            auto font = attribute(_reader, QLatin1String("ascii"));
            if (font.isEmpty()) {
                font = attribute(_reader, QLatin1String("hAnsi"));
            }
            if (!font.isEmpty()) {
                properties.font = font;
            }
        } else if (_isRun && name == QLatin1String("sz")) {
            if (const auto value = numberAttribute(_reader, QLatin1String("val"))) {
                properties.size = value.value() / 2.0;
            }
        } else if (_isRun && name == QLatin1String("color")) {
            properties.color = attribute(_reader, QLatin1String("val"));
        }
    }
    return properties;
}

struct DocxStyles {
    DocxProperties defaultParagraph;
    DocxProperties defaultRun;
    QHash<QString, std::pair<DocxProperties, DocxProperties>> styles;
    QHash<QString, QString> basedOn;

    std::pair<DocxProperties, DocxProperties> resolve(const QString& _styleId, int _depth = 0) const
    {
        std::pair<DocxProperties, DocxProperties> result;
        if (_styleId.isEmpty() || _depth > 10 || !styles.contains(_styleId)) {
            return result;
        }
        result = resolve(basedOn.value(_styleId), _depth + 1);
        const auto& own = styles[_styleId];
        result.first.merge(own.first);
        result.second.merge(own.second);
        return result;
    }
};

DocxStyles readStyles(const QByteArray& _xml)
{
    DocxStyles styles;
    QXmlStreamReader reader(_xml);
    QString styleId;
    bool inParagraphDefaults = false;
    bool inRunDefaults = false;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isEndElement()) {
            const auto name = reader.name();
            if (name == QLatin1String("style")) {
                styleId.clear();
            } else if (name == QLatin1String("pPrDefault")) {
                inParagraphDefaults = false;
            } else if (name == QLatin1String("rPrDefault")) {
                inRunDefaults = false;
            }
            continue;
        }
        if (!reader.isStartElement()) {
            continue;
        }

        const auto name = reader.name();
        if (name == QLatin1String("pPrDefault")) {
            inParagraphDefaults = true;
        } else if (name == QLatin1String("rPrDefault")) {
            inRunDefaults = true;
        } else if (name == QLatin1String("style")) {
            styleId = attribute(reader, QLatin1String("type")) == QLatin1String("paragraph")
                ? attribute(reader, QLatin1String("styleId"))
                : QString();
        } else if (name == QLatin1String("basedOn") && !styleId.isEmpty()) {
            styles.basedOn.insert(styleId, attribute(reader, QLatin1String("val")));
        } else if (name == QLatin1String("pPr")) {
            const auto properties = readProperties(reader, false);
            if (inParagraphDefaults) {
                styles.defaultParagraph.merge(properties);
            } else if (!styleId.isEmpty()) {
                styles.styles[styleId].first.merge(properties);
            }
        } else if (name == QLatin1String("rPr")) {
            const auto properties = readProperties(reader, true);
            if (inRunDefaults) {
                styles.defaultRun.merge(properties);
            } else if (!styleId.isEmpty()) {
                styles.styles[styleId].second.merge(properties);
            }
        }
    }
    return styles;
}

/**
 * @brief Read a w:r element, the reader is left on its end
 * @return false when the run holds a picture or another object
 */
bool readRun(QXmlStreamReader& _reader, DocxProperties& _properties, QString& _text)
{
    while (!_reader.atEnd()) {
        _reader.readNext();
        if (_reader.isEndElement() && _reader.name() == QLatin1String("r")) {
            break;
        }
        if (!_reader.isStartElement()) {
            continue;
        }

        const auto name = _reader.name();
        if (name == QLatin1String("rPr")) {
            _properties.merge(readProperties(_reader, true));
        } else if (name == QLatin1String("t")) {
            _text += _reader.readElementText();
        } else if (name == QLatin1String("tab")) {
            _text += QLatin1Char('\t');
        } else if (name == QLatin1String("br")) {
            //
            // The Google Doc export leaves the page breaks out, so a break is a line break
            //
            if (attribute(_reader, QLatin1String("type")) != QLatin1String("page")) {
                _text += QChar(0x000B);
            }
        } else if (name == QLatin1String("cr")) {
            _text += QChar(0x000B);
        } else if (name == QLatin1String("drawing") || name == QLatin1String("pict")
                   || name == QLatin1String("object")) {
            return false;
        }
    }
    return true;
}

} // namespace


// ****


bool GoogleDocTextStyle::isSame(const GoogleDocTextStyle& _other) const
{
    return bold == _other.bold && italic == _other.italic && underline == _other.underline
        && fontFamily.compare(_other.fontFamily, Qt::CaseInsensitive) == 0
        && std::abs(fontSize - _other.fontSize) < 0.3
        && isSameColor(foreground, _other.foreground, Qt::black)
        && isSameColor(background, _other.background);
}

QJsonObject GoogleDocTextStyle::toJson() const
{
    QJsonObject json{ { "bold", bold }, { "italic", italic }, { "underline", underline } };
    if (!fontFamily.isEmpty()) {
        json.insert("weightedFontFamily", QJsonObject{ { "fontFamily", fontFamily } });
    }
    if (fontSize > 0.0) {
        json.insert("fontSize", dimension(fontSize));
    }
    if (foreground.isValid()) {
        json.insert("foregroundColor", optionalColor(foreground));
    }
    if (background.isValid()) {
        json.insert("backgroundColor", optionalColor(background));
    }
    return json;
}

QString GoogleDocTextStyle::fields() const
{
    //
    // A field in the mask without a value is reset, it clears a color left by the old text
    //
    QString fields = QStringLiteral("bold,italic,underline,foregroundColor,backgroundColor");
    if (!fontFamily.isEmpty()) {
        fields += QStringLiteral(",weightedFontFamily");
    }
    if (fontSize > 0.0) {
        fields += QStringLiteral(",fontSize");
    }
    return fields;
}

bool GoogleDocParagraphStyle::isSame(const GoogleDocParagraphStyle& _other) const
{
    return std::abs(indentStart - _other.indentStart) < kLengthTolerance
        && std::abs(indentEnd - _other.indentEnd) < kLengthTolerance
        && std::abs(indentFirstLine - _other.indentFirstLine) < kLengthTolerance
        && std::abs(spaceAbove - _other.spaceAbove) < kLengthTolerance
        && std::abs(spaceBelow - _other.spaceBelow) < kLengthTolerance
        && std::abs(lineSpacing - _other.lineSpacing) < 1.0 && alignment == _other.alignment
        && isSameColor(shading, _other.shading);
}

QJsonObject GoogleDocParagraphStyle::toJson() const
{
    QJsonObject json{
        { "indentStart", dimension(indentStart) },
        { "indentEnd", dimension(indentEnd) },
        { "indentFirstLine", dimension(indentFirstLine) },
        { "spaceAbove", dimension(spaceAbove) },
        { "spaceBelow", dimension(spaceBelow) },
        { "lineSpacing", lineSpacing },
        { "alignment", alignment },
    };
    if (shading.isValid()) {
        json.insert("shading", QJsonObject{ { "backgroundColor", optionalColor(shading) } });
    }
    return json;
}

QString GoogleDocParagraphStyle::fields()
{
    return QStringLiteral(
        "indentStart,indentEnd,indentFirstLine,spaceAbove,spaceBelow,lineSpacing,alignment,shading");
}

QString GoogleDocParagraphStyle::key() const
{
    const auto half = [](qreal _value) { return QString::number(std::round(_value * 2.0) / 2.0); };
    return QStringList{ half(indentStart),
                        half(indentEnd),
                        half(indentFirstLine),
                        half(spaceAbove),
                        half(spaceBelow),
                        QString::number(std::round(lineSpacing)),
                        alignment,
                        shading.isValid() ? shading.name() : QString() }
        .join(QLatin1Char('|'));
}

bool GoogleDocContent::isValid() const
{
    return problem == Problem::None;
}

QString GoogleDocContent::text() const
{
    QStringList texts;
    texts.reserve(paragraphs.size());
    for (const auto& paragraph : paragraphs) {
        texts.append(paragraph.text);
    }
    return texts.join(QLatin1Char('\n'));
}

bool GoogleDocUpdate::isEmpty() const
{
    return requests.isEmpty();
}


// ****


GoogleDocContent googleDocContentFromDocx(const QByteArray& _docx)
{
    GoogleDocContent content;

    QByteArray documentXml;
    QByteArray stylesXml;
    {
        QBuffer buffer;
        buffer.setData(_docx);
        buffer.open(QIODevice::ReadOnly);
        QtZipReader reader(&buffer);
        if (!reader.isReadable() || reader.status() != QtZipReader::NoError) {
            content.problem = GoogleDocContent::Problem::Unreadable;
            return content;
        }
        documentXml = reader.fileData(QStringLiteral("word/document.xml"));
        stylesXml = reader.fileData(QStringLiteral("word/styles.xml"));
    }
    if (documentXml.isEmpty()) {
        content.problem = GoogleDocContent::Problem::Unreadable;
        return content;
    }

    const auto styles = readStyles(stylesXml);
    QXmlStreamReader reader(documentXml);
    while (!reader.atEnd()) {
        reader.readNext();
        if (!reader.isStartElement()) {
            continue;
        }
        if (reader.name() == QLatin1String("tbl")) {
            content.problem = GoogleDocContent::Problem::Table;
            return content;
        }
        if (reader.name() != QLatin1String("p")) {
            continue;
        }

        //
        // Paragraph: defaults, then its style, then its own properties
        //
        DocxProperties paragraphProperties = styles.defaultParagraph;
        DocxProperties runProperties = styles.defaultRun;
        DocxProperties ownProperties;
        QString styleId;
        GoogleDocParagraph paragraph;
        bool isStyleApplied = false;
        const auto applyStyle = [&] {
            if (isStyleApplied) {
                return;
            }
            isStyleApplied = true;
            const auto style
                = styles.resolve(styleId.isEmpty() ? QStringLiteral("Normal") : styleId);
            paragraphProperties.merge(style.first);
            paragraphProperties.merge(ownProperties);
            runProperties.merge(style.second);
        };
        while (!reader.atEnd()) {
            reader.readNext();
            if (reader.isEndElement() && reader.name() == QLatin1String("p")) {
                break;
            }
            if (!reader.isStartElement()) {
                continue;
            }

            const auto name = reader.name();
            if (name == QLatin1String("pPr")) {
                ownProperties = readProperties(reader, false, &styleId);
                applyStyle();
            } else if (name == QLatin1String("r")) {
                applyStyle();
                auto properties = runProperties;
                QString text;
                if (!readRun(reader, properties, text)) {
                    content.problem = GoogleDocContent::Problem::Object;
                    return content;
                }
                paragraph.text += text;
                appendRun(paragraph.runs, text.size(), properties.textStyle());
            } else if (name == QLatin1String("t")) {
                //
                // Text outside of a run, the exporter writes so the empty lines between paragraphs
                //
                applyStyle();
                const auto text = reader.readElementText();
                paragraph.text += text;
                appendRun(paragraph.runs, text.size(), runProperties.textStyle());
            }
        }
        applyStyle();
        paragraph.style = paragraphProperties.paragraphStyle();
        content.paragraphs.append(paragraph);
    }
    if (reader.hasError()) {
        content.problem = GoogleDocContent::Problem::Unreadable;
        content.paragraphs.clear();
    }
    return content;
}

GoogleDocContent googleDocContentFromJson(const QJsonObject& _document)
{
    GoogleDocContent content;
    content.revisionId = _document.value("revisionId").toString();
    if (!_document.value("body").isObject()) {
        content.problem = GoogleDocContent::Problem::Unreadable;
        return content;
    }

    QHash<QString, std::pair<QJsonObject, QJsonObject>> namedStyles;
    for (const auto& style : _document.value("namedStyles").toObject().value("styles").toArray()) {
        const auto object = style.toObject();
        namedStyles.insert(object.value("namedStyleType").toString(),
                           { object.value("paragraphStyle").toObject(),
                             object.value("textStyle").toObject() });
    }

    const auto elements = _document.value("body").toObject().value("content").toArray();
    int expectedStart = 1;
    for (int index = 0; index < elements.size(); ++index) {
        const auto element = elements.at(index).toObject();
        if (element.contains("sectionBreak") && index == 0) {
            continue;
        }
        if (element.contains("table")) {
            content.problem = GoogleDocContent::Problem::Table;
            return content;
        }
        if (!element.contains("paragraph")) {
            content.problem = GoogleDocContent::Problem::Object;
            return content;
        }
        if (element.value("startIndex").toInt() != expectedStart) {
            content.problem = GoogleDocContent::Problem::Unreadable;
            return content;
        }
        expectedStart = element.value("endIndex").toInt();

        const auto paragraphJson = element.value("paragraph").toObject();
        const auto ownStyle = paragraphJson.value("paragraphStyle").toObject();
        auto namedStyleType = ownStyle.value("namedStyleType").toString();
        if (namedStyleType.isEmpty()) {
            namedStyleType = QStringLiteral("NORMAL_TEXT");
        }
        const auto namedStyle = namedStyles.value(namedStyleType);

        GoogleDocParagraph paragraph;
        applyJson(paragraph.style, namedStyles.value(QStringLiteral("NORMAL_TEXT")).first);
        applyJson(paragraph.style, namedStyle.first);
        applyJson(paragraph.style, ownStyle);

        GoogleDocTextStyle baseTextStyle;
        applyJson(baseTextStyle, namedStyles.value(QStringLiteral("NORMAL_TEXT")).second);
        applyJson(baseTextStyle, namedStyle.second);

        for (const auto& item : paragraphJson.value("elements").toArray()) {
            const auto paragraphElement = item.toObject();
            if (!paragraphElement.contains("textRun")) {
                content.problem = GoogleDocContent::Problem::Object;
                return content;
            }
            const auto run = paragraphElement.value("textRun").toObject();
            if (!run.value("suggestedInsertionIds").toArray().isEmpty()
                || !run.value("suggestedDeletionIds").toArray().isEmpty()) {
                content.problem = GoogleDocContent::Problem::Suggestion;
                return content;
            }
            auto style = baseTextStyle;
            applyJson(style, run.value("textStyle").toObject());
            const auto text = run.value("content").toString();
            paragraph.text += text;
            appendRun(paragraph.runs, text.size(), style);
        }

        //
        // The paragraph ends with its new line
        //
        if (!paragraph.text.endsWith(QLatin1Char('\n'))) {
            content.problem = GoogleDocContent::Problem::Unreadable;
            return content;
        }
        paragraph.text.chop(1);
        if (!paragraph.runs.isEmpty()) {
            if (--paragraph.runs.last().length == 0) {
                paragraph.runs.removeLast();
            }
        }
        content.paragraphs.append(paragraph);
    }
    if (content.paragraphs.isEmpty()) {
        content.problem = GoogleDocContent::Problem::Unreadable;
    }
    return content;
}


// ****


namespace {

/**
 * @brief Pairs of equal items of the longest common subsequence, none when it is too big
 */
template<typename Equal>
QVector<std::pair<int, int>> commonSubsequence(int _lhsSize, int _rhsSize, Equal _equal)
{
    QVector<std::pair<int, int>> pairs;
    if (_lhsSize == 0 || _rhsSize == 0
        || static_cast<qint64>(_lhsSize + 1) * (_rhsSize + 1) > kMaxLcsCells) {
        return pairs;
    }

    //
    // The length of the subsequence is not longer than the shorter side, which is not longer than
    // the square root of the cells limit, so it fits 16 bits
    //
    const int width = _rhsSize + 1;
    QVector<quint16> table((_lhsSize + 1) * width, 0);
    for (int lhs = _lhsSize - 1; lhs >= 0; --lhs) {
        for (int rhs = _rhsSize - 1; rhs >= 0; --rhs) {
            table[lhs * width + rhs] = _equal(lhs, rhs)
                ? table[(lhs + 1) * width + rhs + 1] + 1
                : std::max(table[(lhs + 1) * width + rhs], table[lhs * width + rhs + 1]);
        }
    }
    int lhs = 0;
    int rhs = 0;
    while (lhs < _lhsSize && rhs < _rhsSize) {
        if (_equal(lhs, rhs)
            && table[lhs * width + rhs] == table[(lhs + 1) * width + rhs + 1] + 1) {
            pairs.append({ lhs, rhs });
            ++lhs;
            ++rhs;
        } else if (table[(lhs + 1) * width + rhs] >= table[lhs * width + rhs + 1]) {
            ++lhs;
        } else {
            ++rhs;
        }
    }
    return pairs;
}

struct TextEdit {
    /**
     * @brief Index in the Google Doc before the edits
     */
    int index = 0;
    int deleteLength = 0;
    QString insertText;
};

/**
 * @brief Code points of a text with their positions, a surrogate pair is never split
 */
struct Tokens {
    QVector<char32_t> codes;
    QVector<int> positions;

    explicit Tokens(QStringView _text)
    {
        for (int position = 0; position < _text.size();) {
            positions.append(position);
            const auto unit = _text.at(position);
            if (unit.isHighSurrogate() && position + 1 < _text.size()
                && _text.at(position + 1).isLowSurrogate()) {
                codes.append(QChar::surrogateToUcs4(unit, _text.at(position + 1)));
                position += 2;
            } else {
                codes.append(unit.unicode());
                position += 1;
            }
        }
        positions.append(_text.size());
    }

    int size() const
    {
        return codes.size();
    }
};

/**
 * @brief Smallest edits turning the old text, which starts at the given Doc index, into the new
 */
void appendTextEdits(QStringView _old, QStringView _new, int _index, QVector<TextEdit>& _edits)
{
    const Tokens oldTokens(_old);
    const Tokens newTokens(_new);

    int prefix = 0;
    while (prefix < oldTokens.size() && prefix < newTokens.size()
           && oldTokens.codes[prefix] == newTokens.codes[prefix]) {
        ++prefix;
    }
    int suffix = 0;
    while (suffix < oldTokens.size() - prefix && suffix < newTokens.size() - prefix
           && oldTokens.codes[oldTokens.size() - 1 - suffix]
               == newTokens.codes[newTokens.size() - 1 - suffix]) {
        ++suffix;
    }

    const int oldCount = oldTokens.size() - prefix - suffix;
    const int newCount = newTokens.size() - prefix - suffix;
    if (oldCount == 0 && newCount == 0) {
        return;
    }
    auto pairs = commonSubsequence(oldCount, newCount, [&](int _lhs, int _rhs) {
        return oldTokens.codes[prefix + _lhs] == newTokens.codes[prefix + _rhs];
    });
    pairs.append({ oldCount, newCount });

    int oldToken = 0;
    int newToken = 0;
    for (const auto& pair : std::as_const(pairs)) {
        if (pair.first > oldToken || pair.second > newToken) {
            const int oldStart = oldTokens.positions[prefix + oldToken];
            const int oldEnd = oldTokens.positions[prefix + pair.first];
            const int newStart = newTokens.positions[prefix + newToken];
            const int newEnd = newTokens.positions[prefix + pair.second];
            _edits.append({ _index + oldStart, oldEnd - oldStart,
                            _new.mid(newStart, newEnd - newStart).toString() });
        }
        oldToken = pair.first + 1;
        newToken = pair.second + 1;
    }
}

/**
 * @brief Do the runs of two paragraphs with the same text have the same styles
 */
bool haveSameRuns(const QVector<GoogleDocRun>& _lhs, const QVector<GoogleDocRun>& _rhs)
{
    int lhsIndex = 0;
    int rhsIndex = 0;
    int lhsLeft = _lhs.isEmpty() ? 0 : _lhs.first().length;
    int rhsLeft = _rhs.isEmpty() ? 0 : _rhs.first().length;
    while (lhsIndex < _lhs.size() && rhsIndex < _rhs.size()) {
        if (!_lhs[lhsIndex].style.isSame(_rhs[rhsIndex].style)) {
            return false;
        }
        const int step = std::min(lhsLeft, rhsLeft);
        lhsLeft -= step;
        rhsLeft -= step;
        if (lhsLeft == 0 && ++lhsIndex < _lhs.size()) {
            lhsLeft = _lhs[lhsIndex].length;
        }
        if (rhsLeft == 0 && ++rhsIndex < _rhs.size()) {
            rhsLeft = _rhs[rhsIndex].length;
        }
    }
    return lhsIndex == _lhs.size() && rhsIndex == _rhs.size();
}

QJsonObject range(int _start, int _end)
{
    return { { "startIndex", _start }, { "endIndex", _end } };
}

} // namespace

GoogleDocUpdate googleDocUpdate(const GoogleDocContent& _current, const GoogleDocContent& _target)
{
    GoogleDocUpdate update;
    if (!_current.isValid() || !_target.isValid() || _current.paragraphs.isEmpty()) {
        return update;
    }

    const auto& current = _current.paragraphs;
    auto target = _target.paragraphs;
    if (target.isEmpty()) {
        target.append(GoogleDocParagraph());
    }
    const int currentSize = current.size();
    const int targetSize = target.size();

    //
    // Paragraphs that stay: the same beginning, the same end and the longest common subsequence of
    // what is left between them
    //
    QVector<std::pair<int, int>> pairs;
    int prefix = 0;
    while (prefix < currentSize && prefix < targetSize
           && current[prefix].text == target[prefix].text) {
        pairs.append({ prefix, prefix });
        ++prefix;
    }
    int suffix = 0;
    while (suffix < currentSize - prefix && suffix < targetSize - prefix
           && current[currentSize - 1 - suffix].text == target[targetSize - 1 - suffix].text) {
        ++suffix;
    }
    const auto middle = commonSubsequence(
        currentSize - prefix - suffix, targetSize - prefix - suffix, [&](int _lhs, int _rhs) {
            return current[prefix + _lhs].text == target[prefix + _rhs].text;
        });
    for (const auto& pair : middle) {
        pairs.append({ prefix + pair.first, prefix + pair.second });
    }
    for (int index = suffix - 1; index >= 0; --index) {
        pairs.append({ currentSize - 1 - index, targetSize - 1 - index });
    }

    //
    // Texts joined with new lines, without the last new line of the Doc which can't be deleted.
    // A character of the current text at position p has the Doc index p + 1.
    //
    const QString currentText = _current.text();
    QString targetText;
    {
        QStringList texts;
        for (const auto& paragraph : std::as_const(target)) {
            texts.append(paragraph.text);
        }
        targetText = texts.join(QLatin1Char('\n'));
    }
    QVector<int> currentOffsets(currentSize + 1, 0);
    for (int index = 0; index < currentSize; ++index) {
        currentOffsets[index + 1] = currentOffsets[index] + current[index].text.size() + 1;
    }
    QVector<int> targetOffsets(targetSize + 1, 0);
    for (int index = 0; index < targetSize; ++index) {
        targetOffsets[index + 1] = targetOffsets[index] + target[index].text.size() + 1;
    }

    //
    // Changed parts between the paragraphs that stay
    //
    QVector<TextEdit> edits;
    QVector<bool> isTouched(targetSize, false);
    int currentFrom = 0;
    int targetFrom = 0;
    auto withEnd = pairs;
    withEnd.append({ currentSize, targetSize });
    for (const auto& pair : std::as_const(withEnd)) {
        const int currentTo = pair.first;
        const int targetTo = pair.second;
        if (currentTo > currentFrom || targetTo > targetFrom) {
            int oldStart = 0;
            int oldEnd = 0;
            int newStart = 0;
            int newEnd = 0;
            if (currentTo < currentSize) {
                //
                // Paragraphs with their new lines
                //
                oldStart = currentOffsets[currentFrom];
                oldEnd = currentOffsets[currentTo];
                newStart = targetOffsets[targetFrom];
                newEnd = targetOffsets[targetTo];
            } else if (currentFrom < currentSize && targetFrom < targetSize) {
                //
                // The end of the Doc, without the last new line
                //
                oldStart = currentOffsets[currentFrom];
                oldEnd = currentText.size();
                newStart = targetOffsets[targetFrom];
                newEnd = targetText.size();
            } else if (currentFrom < currentSize) {
                //
                // Paragraphs removed from the end, with the new line before them
                //
                oldStart = currentOffsets[currentFrom] - 1;
                oldEnd = currentText.size();
                newStart = newEnd = targetText.size();
            } else {
                //
                // Paragraphs added at the end, with the new line before them
                //
                oldStart = oldEnd = currentText.size();
                newStart = targetOffsets[targetFrom] - 1;
                newEnd = targetText.size();
            }
            appendTextEdits(QStringView(currentText).mid(oldStart, oldEnd - oldStart),
                            QStringView(targetText).mid(newStart, newEnd - newStart),
                            oldStart + 1, edits);

            for (int index = targetFrom; index < targetTo; ++index) {
                isTouched[index] = true;
            }
            //
            // Paragraphs around a removed one are joined, they may get the style of the other
            //
            if (targetTo == targetFrom) {
                if (targetFrom > 0) {
                    isTouched[targetFrom - 1] = true;
                }
                if (targetFrom < targetSize) {
                    isTouched[targetFrom] = true;
                }
            }
        }
        currentFrom = currentTo + 1;
        targetFrom = targetTo + 1;
    }

    std::sort(edits.begin(), edits.end(),
              [](const TextEdit& _lhs, const TextEdit& _rhs) { return _lhs.index > _rhs.index; });
    for (const auto& edit : std::as_const(edits)) {
        if (edit.deleteLength > 0) {
            update.requests.append(QJsonObject{
                { "deleteContentRange",
                  QJsonObject{ { "range", range(edit.index, edit.index + edit.deleteLength) } } } });
        }
        if (!edit.insertText.isEmpty()) {
            update.requests.append(QJsonObject{
                { "insertText",
                  QJsonObject{ { "location", QJsonObject{ { "index", edit.index } } },
                               { "text", edit.insertText } } } });
        }
        ++update.textEdits;
    }

    //
    // Styles. A paragraph type looks in the Doc as its paragraphs that stay look there (the
    // conversion of Google Docs may differ a bit from the DOCX), a type that is not there yet uses
    // the style of the DOCX. A paragraph that stays counts only when it is at the indent of its
    // type, otherwise its type was changed in the app.
    //
    QHash<QString, QVector<std::pair<GoogleDocParagraphStyle, int>>> votes;
    for (const auto& pair : std::as_const(pairs)) {
        const auto& targetStyle = target[pair.second].style;
        const auto& currentStyle = current[pair.first].style;
        if (std::abs(currentStyle.indentStart - targetStyle.indentStart) > 2.0
            || currentStyle.alignment != targetStyle.alignment) {
            continue;
        }
        auto& styleVotes = votes[targetStyle.key()];
        auto vote = std::find_if(styleVotes.begin(), styleVotes.end(), [&](const auto& _vote) {
            return _vote.first.isSame(currentStyle);
        });
        if (vote == styleVotes.end()) {
            styleVotes.append({ currentStyle, 1 });
        } else {
            ++vote->second;
        }
    }
    const auto styleFor = [&votes](const GoogleDocParagraphStyle& _targetStyle) {
        const auto styleVotes = votes.value(_targetStyle.key());
        if (styleVotes.isEmpty()) {
            return _targetStyle;
        }
        return std::max_element(styleVotes.begin(), styleVotes.end(),
                                [](const auto& _lhs, const auto& _rhs) {
                                    return _lhs.second < _rhs.second;
                                })
            ->first;
    };

    QVector<int> currentFor(targetSize, -1);
    for (const auto& pair : std::as_const(pairs)) {
        currentFor[pair.second] = pair.first;
    }
    for (int index = 0; index < targetSize; ++index) {
        const auto& paragraph = target[index];
        const int start = targetOffsets[index] + 1;
        const int end = start + paragraph.text.size() + 1;
        const auto style = styleFor(paragraph.style);
        const int currentIndex = currentFor[index];
        const bool isChanged = isTouched[index] || currentIndex < 0;

        bool isRestyled = false;
        if (isChanged || !current[currentIndex].style.isSame(style)) {
            update.requests.append(QJsonObject{
                { "updateParagraphStyle",
                  QJsonObject{ { "range", range(start, end) },
                               { "paragraphStyle", style.toJson() },
                               { "fields", GoogleDocParagraphStyle::fields() } } } });
            isRestyled = true;
        }
        if (!paragraph.text.isEmpty()
            && (isChanged || !haveSameRuns(current[currentIndex].runs, paragraph.runs))) {
            int runStart = start;
            for (const auto& run : paragraph.runs) {
                update.requests.append(QJsonObject{
                    { "updateTextStyle",
                      QJsonObject{ { "range", range(runStart, runStart + run.length) },
                                   { "textStyle", run.style.toJson() },
                                   { "fields", run.style.fields() } } } });
                runStart += run.length;
            }
            isRestyled = true;
        }
        if (isRestyled && !isChanged) {
            ++update.restyledParagraphs;
        }
    }
    return update;
}

} // namespace BusinessLayer

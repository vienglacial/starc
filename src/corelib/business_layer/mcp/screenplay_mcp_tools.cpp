#include "screenplay_mcp_tools.h"

#include <business_layer/import/screenplay/screenplay_fountain_importer.h>
#include <business_layer/model/abstract_model_xml.h>
#include <business_layer/model/screenplay/screenplay_information_model.h>
#include <business_layer/model/screenplay/text/screenplay_text_model.h>
#include <business_layer/model/simple_text/simple_text_model.h>
#include <business_layer/model/text/text_model_folder_item.h>
#include <business_layer/model/text/text_model_group_item.h>
#include <business_layer/model/text/text_model_splitter_item.h>
#include <business_layer/model/text/text_model_text_item.h>
#include <business_layer/model/text/text_model_xml.h>
#include <business_layer/templates/text_template.h>
#include <utils/helpers/text_helper.h>

#include <QJsonObject>
#include <QRegularExpression>
#include <QTextLayout>
#include <QXmlStreamReader>

#include <algorithm>
#include <functional>


namespace BusinessLayer {
namespace ScreenplayMcpTools {

namespace {

/**
 * @brief Marker line before each scene in readScreenplay(), dropped if Claude sends it back
 */
const QRegularExpression kSceneMarker(QStringLiteral("^--- Scene \\d+[^\\n]*---\\s*$"),
                                      QRegularExpression::MultilineOption);

/**
 * @brief Headings the Fountain importer knows without a leading dot
 */
const QRegularExpression kKnownHeading(QStringLiteral("^(INT|EXT|EST|I/E)[\\./ ]"),
                                       QRegularExpression::CaseInsensitiveOption);

void forEachItem(TextModelItem* _item, const std::function<void(TextModelItem*)>& _callback)
{
    for (int row = 0; row < _item->childCount(); ++row) {
        const auto child = _item->childAt(row);
        _callback(child);
        forEachItem(child, _callback);
    }
}

bool isScene(const TextModelItem* _item)
{
    return _item->type() == TextModelItemType::Group
        && static_cast<const TextModelGroupItem*>(_item)->groupType() == TextGroupType::Scene;
}

/**
 * @brief Blank lines before a paragraph, as in ScreenplayFountainExporter::addIndentationAtBegin
 */
int blankLinesBetween(TextParagraphType _previous, TextParagraphType _current)
{
    auto isDialoguePart = [](TextParagraphType _type) {
        return _type == TextParagraphType::Character || _type == TextParagraphType::Parenthetical
            || _type == TextParagraphType::Dialogue || _type == TextParagraphType::Lyrics;
    };
    if (_previous == TextParagraphType::Undefined) {
        return 0;
    }
    if (isDialoguePart(_previous) && _previous != TextParagraphType::Character
        && isDialoguePart(_current) && _current != TextParagraphType::Character) {
        return 0;
    }
    if (_previous == TextParagraphType::Character
        && (_current == TextParagraphType::Parenthetical
            || _current == TextParagraphType::Dialogue || _current == TextParagraphType::Lyrics)) {
        return 0;
    }
    return 1;
}

/**
 * @brief Fountain line of a paragraph, empty if the paragraph isn't written
 */
QString fountainLine(const TextModelTextItem* _item)
{
    auto text = _item->text();
    switch (_item->paragraphType()) {
    case TextParagraphType::SceneHeading: {
        return kKnownHeading.match(text).hasMatch() ? text : QLatin1Char('.') + text;
    }
    case TextParagraphType::Character: {
        if (!TextHelper::isUppercase(text)) {
            text.prepend(QLatin1Char('@'));
        }
        if (_item->isInFirstColumn().has_value() && !_item->isInFirstColumn().value()) {
            text.append(QLatin1String(" ^"));
        }
        return text;
    }
    case TextParagraphType::Parenthetical: {
        return text.startsWith(QLatin1Char('(')) ? text : QLatin1Char('(') + text + QLatin1Char(')');
    }
    case TextParagraphType::Dialogue: {
        return text;
    }
    case TextParagraphType::Lyrics: {
        return QLatin1String("~ ") + text;
    }
    case TextParagraphType::Transition: {
        return TextHelper::isUppercase(text) && text.endsWith(QLatin1String("TO:"))
            ? text
            : QLatin1String("> ") + text;
    }
    case TextParagraphType::BeatHeading: {
        return QLatin1String("= ") + text;
    }
    case TextParagraphType::InlineNote: {
        return QLatin1String("[[") + text + QLatin1String("]]");
    }
    case TextParagraphType::Action:
    case TextParagraphType::Shot:
    case TextParagraphType::UnformattedText: {
        //
        // An upper case action would be read as a character
        //
        return TextHelper::isUppercase(text) && !text.trimmed().isEmpty() ? QLatin1Char('!') + text
                                                                           : text;
    }
    default: {
        return {};
    }
    }
}

/**
 * @brief Scenes parsed from a Fountain text, created by the model but not inserted in it
 */
QVector<TextModelItem*> parseScenes(ScreenplayTextModel* _model, QString _fountain,
                                    QString* _error)
{
    _fountain.remove(kSceneMarker);
    _fountain.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    if (_fountain.trimmed().isEmpty()) {
        return {};
    }

    //
    // The importer looks for blank lines around headings and transitions ("CUT TO:"), so the first
    // and the last line need them too
    //
    _fountain.prepend(QLatin1Char('\n')).append(QLatin1Char('\n'));

    const ScreenplayFountainImporter importer;
    const bool keepSceneNumbers = false;
    const auto xml = importer.screenplayText(_fountain, keepSceneNumbers).text;

    QVector<TextModelItem*> items;
    bool hasLooseText = false;
    bool hasFolders = false;
    //
    // ScreenplayTextModel overrides the type based factories and hides the reader based ones
    //
    const TextModel* factory = _model;
    QXmlStreamReader reader(xml);
    reader.readNextStartElement(); // document
    reader.readNextStartElement();
    while (!reader.atEnd() && !reader.hasError()) {
        const auto tag = reader.name().toString();
        if (tag == xml::kDocumentTag) {
            break;
        }

        if (textFolderTypeFromString(tag) != TextFolderType::Undefined) {
            delete factory->createFolderItem(reader);
            hasFolders = true;
        } else if (textGroupTypeFromString(tag) != TextGroupType::Undefined) {
            auto item = factory->createGroupItem(reader);
            if (isScene(item)) {
                items.append(item);
            } else {
                delete item;
                hasLooseText = true;
            }
        } else if (tag == xml::kSplitterTag) {
            delete factory->createSplitterItem(reader);
        } else {
            auto item = factory->createTextItem(reader);
            if (!item->text().trimmed().isEmpty()) {
                hasLooseText = true;
            }
            delete item;
        }
    }

    if (hasFolders || hasLooseText || items.isEmpty()) {
        qDeleteAll(items);
        *_error = hasFolders
            ? QStringLiteral("Sections (lines starting with #) are not supported here, send scenes "
                             "only.")
            : QStringLiteral("The Fountain text must start with a scene heading (for example "
                             "\"NỘI. NHÀ - NGÀY\" or \".HEADING\"), and every paragraph must belong "
                             "to a scene.");
        return {};
    }
    return items;
}

/**
 * @brief Move a text part after replacing _removed characters at _position with _added ones
 */
template<typename Part>
QVector<Part> shiftedParts(const QVector<Part>& _parts, int _position, int _removed, int _added)
{
    QVector<Part> result;
    const int delta = _added - _removed;
    const int changeEnd = _position + _removed;
    for (auto part : _parts) {
        int from = part.from;
        int end = part.from + part.length;
        if (end <= _position) {
            //
            // ... before the change
            //
        } else if (from >= changeEnd) {
            from += delta;
            end += delta;
        } else {
            from = std::min(from, _position);
            end = end >= changeEnd ? end + delta : _position + _added;
        }
        part.from = from;
        part.length = end - from;
        if (part.length > 0) {
            result.append(part);
        }
    }
    return result;
}

} // namespace


QVector<TextModelGroupItem*> scenes(const ScreenplayTextModel* _model)
{
    QVector<TextModelGroupItem*> result;
    if (_model == nullptr) {
        return result;
    }

    std::function<void(TextModelItem*)> collect = [&result, &collect](TextModelItem* _item) {
        for (int row = 0; row < _item->childCount(); ++row) {
            const auto child = _item->childAt(row);
            if (isScene(child)) {
                result.append(static_cast<TextModelGroupItem*>(child));
            } else if (child->type() == TextModelItemType::Folder) {
                collect(child);
            }
        }
    };
    collect(_model->itemForIndex({}));
    return result;
}

QString sceneToFountain(const TextModelGroupItem* _scene)
{
    QString result;
    auto previousType = TextParagraphType::Undefined;
    forEachItem(const_cast<TextModelGroupItem*>(_scene), [&](TextModelItem* _item) {
        if (_item->type() != TextModelItemType::Text) {
            return;
        }
        const auto textItem = static_cast<TextModelTextItem*>(_item);
        const auto line = fountainLine(textItem);
        if (line.isEmpty()) {
            return;
        }
        const auto type = textItem->paragraphType();
        if (previousType != TextParagraphType::Undefined) {
            result.append(QString(QLatin1Char('\n')).repeated(1 + blankLinesBetween(previousType, type)));
        }
        result.append(line);
        previousType = type;
    });
    return result;
}

QString readScreenplay(const ScreenplayTextModel* _model, int _from, int _to)
{
    const auto allScenes = scenes(_model);
    if (allScenes.isEmpty()) {
        return QStringLiteral("The screenplay has no scenes yet.");
    }

    const int from = std::max(1, _from);
    const int to = _to <= 0 ? allScenes.size() : std::min<int>(_to, allScenes.size());
    QString result;
    if (const auto information = _model->informationModel(); information != nullptr) {
        result += QStringLiteral("Screenplay: %1\n").arg(information->name());
        if (!information->logline().isEmpty()) {
            result += QStringLiteral("Logline: %1\n").arg(information->logline());
        }
    }
    result += QStringLiteral("Scenes %1 to %2 of %3.\n").arg(from).arg(to).arg(allScenes.size());
    for (int position = from; position <= to; ++position) {
        const auto scene = allScenes.at(position - 1);
        const auto number = scene->number();
        result += QStringLiteral("\n--- Scene %1%2 ---\n")
                      .arg(position)
                      .arg(number.has_value() && !number->text.isEmpty()
                               ? QStringLiteral(" (number %1 in the app)").arg(number->text)
                               : QString());
        result += sceneToFountain(scene) + QLatin1Char('\n');
    }
    return result;
}

Result replaceScenes(ScreenplayTextModel* _model, int _from, int _to, const QString& _fountain)
{
    const auto allScenes = scenes(_model);
    if (_from < 1 || _to < _from || _to > allScenes.size()) {
        return { true,
                 QStringLiteral("Scenes %1 to %2 don't exist, the screenplay has %3 scenes.")
                     .arg(_from)
                     .arg(_to)
                     .arg(allScenes.size()) };
    }

    const auto fromScene = allScenes.at(_from - 1);
    const auto toScene = allScenes.at(_to - 1);
    const auto parent = fromScene->parent();
    if (toScene->parent() != parent
        || parent->rowOfChild(toScene) - parent->rowOfChild(fromScene) != _to - _from) {
        return { true,
                 QStringLiteral("Scenes %1 to %2 are in different folders or have other text "
                                "between them, replace them in smaller ranges.")
                     .arg(_from)
                     .arg(_to) };
    }

    QString error;
    const auto newScenes = parseScenes(_model, _fountain, &error);
    if (!error.isEmpty()) {
        return { true, error };
    }
    if (newScenes.isEmpty() && _to - _from + 1 == allScenes.size()) {
        return { true, QStringLiteral("A screenplay can't lose all its scenes.") };
    }

    //
    // One scene for one: keep the scene item (color, tags, title, locked number) and replace its
    // paragraphs only
    //
    if (_from == _to && newScenes.size() == 1) {
        const auto source = static_cast<TextModelGroupItem*>(newScenes.constFirst());
        QVector<TextModelItem*> paragraphs;
        while (source->hasChildren()) {
            const auto child = source->childAt(0);
            source->takeItem(child);
            paragraphs.append(child);
        }
        delete source;

        const auto oldFirst = fromScene->childAt(0);
        const auto oldLast = fromScene->childAt(fromScene->childCount() - 1);
        _model->appendItems(paragraphs, fromScene);
        if (oldFirst != nullptr) {
            _model->removeItems(oldFirst, oldLast);
        }
        return { false, QStringLiteral("Scene %1 was replaced.").arg(_from) };
    }

    if (!newScenes.isEmpty()) {
        _model->insertItems(newScenes, toScene);
    }
    _model->removeItems(fromScene, toScene);
    return { false,
             QStringLiteral("Scenes %1 to %2 were replaced with %3 scene(s). Positions of the "
                            "scenes after them changed by %4.")
                 .arg(_from)
                 .arg(_to)
                 .arg(newScenes.size())
                 .arg(newScenes.size() - (_to - _from + 1)) };
}

Result insertScenes(ScreenplayTextModel* _model, int _after, const QString& _fountain)
{
    const auto allScenes = scenes(_model);
    if (_after < 0 || _after > allScenes.size()) {
        return { true,
                 QStringLiteral("There is no scene %1, the screenplay has %2 scenes.")
                     .arg(_after)
                     .arg(allScenes.size()) };
    }

    QString error;
    const auto newScenes = parseScenes(_model, _fountain, &error);
    if (!error.isEmpty()) {
        return { true, error };
    }
    if (newScenes.isEmpty()) {
        return { true, QStringLiteral("The Fountain text has no scenes.") };
    }

    if (_after > 0) {
        _model->insertItems(newScenes, allScenes.at(_after - 1));
    } else if (allScenes.isEmpty()) {
        _model->appendItems(newScenes);
    } else {
        const auto first = allScenes.constFirst();
        const auto parent = first->parent();
        const int row = parent->rowOfChild(first);
        if (row == 0) {
            _model->prependItems(newScenes, parent);
        } else {
            _model->insertItems(newScenes, parent->childAt(row - 1));
        }
    }
    return { false,
             QStringLiteral("%1 scene(s) inserted as scene %2 onwards.")
                 .arg(newScenes.size())
                 .arg(_after + 1) };
}

Result replaceText(ScreenplayTextModel* _model, const QString& _oldText, const QString& _newText,
                   int _scene)
{
    if (_oldText.isEmpty()) {
        return { true, QStringLiteral("old_text is empty.") };
    }
    if (_oldText.contains(QLatin1Char('\n')) || _newText.contains(QLatin1Char('\n'))) {
        return { true,
                 QStringLiteral("old_text and new_text must stay inside one paragraph (no line "
                                "breaks). Use replace_scenes to change several paragraphs.") };
    }

    const auto allScenes = scenes(_model);
    if (_scene < 0 || _scene > allScenes.size()) {
        return { true,
                 QStringLiteral("There is no scene %1, the screenplay has %2 scenes.")
                     .arg(_scene)
                     .arg(allScenes.size()) };
    }

    TextModelTextItem* found = nullptr;
    int foundPosition = -1;
    int matches = 0;
    auto search = [&](TextModelItem* _item) {
        if (_item->type() != TextModelItemType::Text) {
            return;
        }
        const auto textItem = static_cast<TextModelTextItem*>(_item);
        int position = textItem->text().indexOf(_oldText);
        while (position >= 0) {
            ++matches;
            found = textItem;
            foundPosition = position;
            position = textItem->text().indexOf(_oldText, position + 1);
        }
    };
    if (_scene > 0) {
        forEachItem(allScenes.at(_scene - 1), search);
    } else {
        forEachItem(_model->itemForIndex({}), search);
    }

    if (matches == 0) {
        return { true,
                 QStringLiteral("old_text was not found. It must match one paragraph exactly "
                                "(read the screenplay again, Fountain marks like @, !, > or "
                                "parentheses are not part of the text).") };
    }
    if (matches > 1) {
        return { true,
                 QStringLiteral("old_text was found %1 times. Add more words around it or give "
                                "the scene.")
                     .arg(matches) };
    }

    //
    // Formats, comments and links follow the text
    //
    const int removed = _oldText.length();
    const int added = _newText.length();
    auto text = found->text();
    text.replace(foundPosition, removed, _newText);

    const auto formats = shiftedParts(found->formats(), foundPosition, removed, added);
    const auto reviewMarks = shiftedParts(found->reviewMarks(), foundPosition, removed, added);
    const auto resourceMarks = shiftedParts(found->resourceMarks(), foundPosition, removed, added);
    const bool hadFormats = !found->formats().isEmpty();

    found->setText(text);
    if (hadFormats) {
        QVector<QTextLayout::FormatRange> ranges;
        for (const auto& format : formats) {
            QTextLayout::FormatRange range;
            range.start = format.from;
            range.length = format.length;
            range.format = format.charFormat();
            ranges.append(range);
        }
        found->setFormats(ranges);
    }
    found->setReviewMarks(reviewMarks);
    found->setResourceMarks(resourceMarks);
    _model->updateItem(found);

    return { false, QStringLiteral("Text replaced.") };
}

QString plainText(const SimpleTextModel* _model)
{
    QStringList lines;
    forEachItem(_model->itemForIndex({}), [&lines](TextModelItem* _item) {
        if (_item->type() == TextModelItemType::Text) {
            lines.append(static_cast<TextModelTextItem*>(_item)->text());
        }
    });
    return lines.join(QLatin1Char('\n'));
}

void setPlainText(SimpleTextModel* _model, const QString& _text)
{
    const auto root = _model->itemForIndex({});
    const auto oldFirst = root->childCount() > 0 ? root->childAt(0) : nullptr;
    const auto oldLast = root->childCount() > 0 ? root->childAt(root->childCount() - 1) : nullptr;

    QVector<TextModelItem*> paragraphs;
    auto lines = QString(_text).replace(QLatin1String("\r\n"), QLatin1String("\n")).split(QLatin1Char('\n'));
    for (const auto& line : std::as_const(lines)) {
        auto item = _model->createTextItem();
        item->setParagraphType(TextParagraphType::Text);
        item->setText(line);
        paragraphs.append(item);
    }

    _model->appendItems(paragraphs);
    if (oldFirst != nullptr) {
        _model->removeItems(oldFirst, oldLast);
    }
}

namespace {

QJsonObject stringProperty(const QString& _description)
{
    return { { "type", "string" }, { "description", _description } };
}

QJsonObject integerProperty(const QString& _description, int _minimum)
{
    return { { "type", "integer" }, { "minimum", _minimum }, { "description", _description } };
}

QJsonObject tool(const QString& _name, const QString& _title, const QString& _description,
                 const QJsonObject& _properties, const QStringList& _required, bool _isReadOnly)
{
    QJsonObject schema{ { "type", "object" },
                        { "properties", _properties },
                        { "additionalProperties", false } };
    if (!_required.isEmpty()) {
        schema["required"] = QJsonArray::fromStringList(_required);
    }
    QJsonObject annotations{ { "title", _title },
                             { "readOnlyHint", _isReadOnly },
                             { "openWorldHint", false } };
    if (!_isReadOnly) {
        annotations["destructiveHint"] = true;
    }
    return { { "name", _name },
             { "title", _title },
             { "description", _description },
             { "inputSchema", schema },
             { "annotations", annotations } };
}

const QString kScreenplayIdDescription
    = QStringLiteral("Id of the screenplay from get_project. Can be left out when the project has "
                     "one screenplay.");

} // namespace

QJsonArray toolDefinitions()
{
    const auto screenplayId = stringProperty(kScreenplayIdDescription);
    return {
        tool(QStringLiteral("get_project"), QStringLiteral("Get the open project"),
             QStringLiteral("Get the project open in Jenny Script: its name, its screenplays (id, "
                            "name, logline, number of scenes) and the names of its characters and "
                            "locations. Call this first."),
             {}, {}, true),
        tool(QStringLiteral("read_screenplay"), QStringLiteral("Read a screenplay"),
             QStringLiteral("Read scenes of a screenplay as Fountain text. Each scene comes after "
                            "a marker line \"--- Scene N ---\": N is the position of the scene "
                            "(from 1), used by the editing tools; the scene number shown in the "
                            "app may differ. The marker lines are not part of the screenplay. "
                            "Long screenplays can be read in parts with from_scene and to_scene."),
             { { "screenplay_id", screenplayId },
               { "from_scene", integerProperty(QStringLiteral("First scene position to read, "
                                                              "default 1."),
                                               1) },
               { "to_scene", integerProperty(QStringLiteral("Last scene position to read, "
                                                            "default the last scene."),
                                             1) } },
             {}, true),
        tool(QStringLiteral("replace_text"), QStringLiteral("Replace text in a paragraph"),
             QStringLiteral("Replace a piece of text inside one paragraph of a screenplay (a "
                            "heading, an action, a dialogue line...). Best for small edits: the "
                            "rest of the scene keeps its formatting and comments. old_text must "
                            "be found exactly once and can't contain line breaks. Use the text "
                            "without Fountain marks (@, !, >, ~, parentheses of parentheticals). "
                            "The writer can undo it with Ctrl+Z."),
             { { "screenplay_id", screenplayId },
               { "old_text", stringProperty(QStringLiteral("Exact text to replace.")) },
               { "new_text", stringProperty(QStringLiteral("Text to put instead, can be "
                                                           "empty to delete.")) },
               { "scene", integerProperty(QStringLiteral("Position of the scene to look in, to "
                                                         "tell apart repeated text."),
                                          1) } },
             { QStringLiteral("old_text"), QStringLiteral("new_text") }, false),
        tool(QStringLiteral("replace_scenes"), QStringLiteral("Replace scenes"),
             QStringLiteral("Replace the scenes from from_scene to to_scene (positions, "
                            "inclusive) with the scenes written in Fountain. Use it to rewrite, "
                            "split, merge or delete scenes (an empty fountain deletes them). "
                            "Every scene must start with a scene heading; write headings the way "
                            "the screenplay does (for example \"NỘI. NHÀ - NGÀY\"), start a "
                            "heading with a dot to force it. Don't write scene numbers or the "
                            "marker lines. Replacing one scene with one scene keeps its color, "
                            "tags and number. Bold and italic of the replaced scenes are lost. "
                            "The writer can undo it with Ctrl+Z."),
             { { "screenplay_id", screenplayId },
               { "from_scene", integerProperty(QStringLiteral("Position of the first scene to "
                                                              "replace."),
                                               1) },
               { "to_scene", integerProperty(QStringLiteral("Position of the last scene to "
                                                            "replace."),
                                             1) },
               { "fountain", stringProperty(QStringLiteral("New scenes in Fountain.")) } },
             { QStringLiteral("from_scene"), QStringLiteral("to_scene"), QStringLiteral("fountain") },
             false),
        tool(QStringLiteral("insert_scenes"), QStringLiteral("Insert scenes"),
             QStringLiteral("Insert new scenes written in Fountain after the scene at position "
                            "after_scene (0 puts them at the beginning). Every scene must start "
                            "with a scene heading. The writer can undo it with Ctrl+Z."),
             { { "screenplay_id", screenplayId },
               { "after_scene", integerProperty(QStringLiteral("Position of the scene to insert "
                                                               "after, 0 for the beginning."),
                                                0) },
               { "fountain", stringProperty(QStringLiteral("New scenes in Fountain.")) } },
             { QStringLiteral("after_scene"), QStringLiteral("fountain") }, false),
        tool(QStringLiteral("set_logline"), QStringLiteral("Set the logline"),
             QStringLiteral("Replace the logline of a screenplay."),
             { { "screenplay_id", screenplayId },
               { "logline", stringProperty(QStringLiteral("New logline.")) } },
             { QStringLiteral("logline") }, false),
        tool(QStringLiteral("read_synopsis"), QStringLiteral("Read the synopsis"),
             QStringLiteral("Read the synopsis of a screenplay, one paragraph per line."),
             { { "screenplay_id", screenplayId } }, {}, true),
        tool(QStringLiteral("set_synopsis"), QStringLiteral("Set the synopsis"),
             QStringLiteral("Replace the whole synopsis of a screenplay, one paragraph per line. "
                            "The writer can undo it with Ctrl+Z."),
             { { "screenplay_id", screenplayId },
               { "text", stringProperty(QStringLiteral("New synopsis.")) } },
             { QStringLiteral("text") }, false),
        tool(QStringLiteral("read_character"), QStringLiteral("Read a character"),
             QStringLiteral("Read the profile of a character: name, age, short description and "
                            "long description."),
             { { "name", stringProperty(QStringLiteral("Character name, as in get_project.")) } },
             { QStringLiteral("name") }, true),
        tool(QStringLiteral("save_character"), QStringLiteral("Create or edit a character"),
             QStringLiteral("Create a character, or change the fields given. Renaming a "
                            "character also renames it in the screenplays. Fields left out stay "
                            "as they are."),
             { { "name", stringProperty(QStringLiteral("Current name, or the name of the new "
                                                       "character.")) },
               { "new_name", stringProperty(QStringLiteral("New name.")) },
               { "age", stringProperty(QStringLiteral("Age.")) },
               { "short_description",
                 stringProperty(QStringLiteral("One sentence description.")) },
               { "long_description", stringProperty(QStringLiteral("Long description.")) } },
             { QStringLiteral("name") }, false),
        tool(QStringLiteral("read_location"), QStringLiteral("Read a location"),
             QStringLiteral("Read the profile of a location: name, short description and long "
                            "description."),
             { { "name", stringProperty(QStringLiteral("Location name, as in get_project.")) } },
             { QStringLiteral("name") }, true),
        tool(QStringLiteral("save_location"), QStringLiteral("Create or edit a location"),
             QStringLiteral("Create a location, or change the fields given. Renaming a location "
                            "also renames it in the screenplays. Fields left out stay as they "
                            "are."),
             { { "name", stringProperty(QStringLiteral("Current name, or the name of the new "
                                                       "location.")) },
               { "new_name", stringProperty(QStringLiteral("New name.")) },
               { "short_description",
                 stringProperty(QStringLiteral("One sentence description.")) },
               { "long_description", stringProperty(QStringLiteral("Long description.")) } },
             { QStringLiteral("name") }, false),
    };
}

QString serverInstructions()
{
    return QStringLiteral(
        "Jenny Script is the screenplay editor the writer has open on this computer. These tools "
        "work on the project open in it right now, and every change shows in the editor at once. "
        "Start with get_project, read before you edit, and prefer replace_text for small "
        "changes. Scenes are addressed by position from 1, as given by read_screenplay. Tell the "
        "writer what you changed: they can undo each change with Ctrl+Z in the app.");
}

} // namespace ScreenplayMcpTools
} // namespace BusinessLayer

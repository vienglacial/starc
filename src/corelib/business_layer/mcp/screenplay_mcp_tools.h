#pragma once

#include <QJsonArray>
#include <QString>
#include <QVector>

#include <corelib_global.h>

namespace BusinessLayer {

class ScreenplayTextModel;
class SimpleTextModel;
class TextModelGroupItem;

/**
 * @brief Jenny Script fork: reading and editing a screenplay for Claude (MCP tools)
 *
 * Scenes are counted by their position in the screenplay, from 1, so that two scenes with the same
 * number stay apart. Every change goes through the model: the editor shows it at once and Ctrl+Z
 * undoes it (changes of one call are saved as one step).
 */
namespace ScreenplayMcpTools {

/**
 * @brief Outcome of an editing tool, the text is for Claude
 */
struct CORE_LIBRARY_EXPORT Result {
    bool isError = false;
    QString text;
};

/**
 * @brief Scenes of the screenplay in their order, folders included
 */
CORE_LIBRARY_EXPORT QVector<TextModelGroupItem*> scenes(const ScreenplayTextModel* _model);

/**
 * @brief Fountain text of a scene, beats included, without its number
 */
CORE_LIBRARY_EXPORT QString sceneToFountain(const TextModelGroupItem* _scene);

/**
 * @brief Scenes from _from to _to (positions from 1, inclusive) with a marker line before each
 */
CORE_LIBRARY_EXPORT QString readScreenplay(const ScreenplayTextModel* _model, int _from, int _to);

/**
 * @brief Replace scenes _from.._to with the scenes of the Fountain text, an empty text removes them
 * @note A single scene replaced with a single scene keeps its color, tags, title and locked number
 */
CORE_LIBRARY_EXPORT Result replaceScenes(ScreenplayTextModel* _model, int _from, int _to,
                                         const QString& _fountain);

/**
 * @brief Insert the scenes of the Fountain text after the scene at _after, 0 is the beginning
 */
CORE_LIBRARY_EXPORT Result insertScenes(ScreenplayTextModel* _model, int _after,
                                        const QString& _fountain);

/**
 * @brief Replace text inside one paragraph, the old text must be found exactly once
 * @param _scene Position of the scene to look in, 0 for the whole screenplay
 */
CORE_LIBRARY_EXPORT Result replaceText(ScreenplayTextModel* _model, const QString& _oldText,
                                       const QString& _newText, int _scene = 0);

/**
 * @brief Text of a simple text document (synopsis), one line per paragraph
 */
CORE_LIBRARY_EXPORT QString plainText(const SimpleTextModel* _model);

/**
 * @brief Replace all text of a simple text document, one paragraph per line
 */
CORE_LIBRARY_EXPORT void setPlainText(SimpleTextModel* _model, const QString& _text);

/**
 * @brief Definitions of the MCP tools of the application (tools/list)
 */
CORE_LIBRARY_EXPORT QJsonArray toolDefinitions();

/**
 * @brief Instructions sent to Claude with the initialize result
 */
CORE_LIBRARY_EXPORT QString serverInstructions();

} // namespace ScreenplayMcpTools

} // namespace BusinessLayer

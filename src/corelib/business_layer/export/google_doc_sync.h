#pragma once

#include <QColor>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QVector>

#include <corelib_global.h>

namespace BusinessLayer {

/**
 * @brief Jenny Script fork: in-place update of a Google Doc
 *
 * Replacing the content of a Google Doc with a new file drops the comments of the readers, so the
 * screenplay is compared with the Doc and only the changed text is deleted and inserted with the
 * Google Docs API (documents.batchUpdate). Comments on the text that stays keep their place.
 */

/**
 * @brief Text style of a run, only the properties Jenny Script sets
 */
struct CORE_LIBRARY_EXPORT GoogleDocTextStyle {
    bool bold = false;
    bool italic = false;
    bool underline = false;
    QString fontFamily;
    qreal fontSize = 0.0;
    /**
     * @brief Invalid colors are the default ones (black text, no highlight)
     */
    QColor foreground;
    QColor background;

    bool isSame(const GoogleDocTextStyle& _other) const;
    QJsonObject toJson() const;
    QString fields() const;
};

/**
 * @brief Paragraph style, lengths in points, indentFirstLine is measured from the margin as in the
 *        Google Docs API (not from indentStart)
 */
struct CORE_LIBRARY_EXPORT GoogleDocParagraphStyle {
    qreal indentStart = 0.0;
    qreal indentEnd = 0.0;
    qreal indentFirstLine = 0.0;
    qreal spaceAbove = 0.0;
    qreal spaceBelow = 0.0;
    /**
     * @brief Percent of a single line
     */
    qreal lineSpacing = 100.0;
    QString alignment = QStringLiteral("START");
    QColor shading;

    bool isSame(const GoogleDocParagraphStyle& _other) const;
    QJsonObject toJson() const;
    static QString fields();
    /**
     * @brief Rounded values, equal for the paragraphs of one type
     */
    QString key() const;
};

struct CORE_LIBRARY_EXPORT GoogleDocRun {
    int length = 0;
    GoogleDocTextStyle style;
};

struct CORE_LIBRARY_EXPORT GoogleDocParagraph {
    /**
     * @brief Text without the final new line, a line break inside is \v as in Google Docs
     */
    QString text;
    GoogleDocParagraphStyle style;
    /**
     * @brief Runs cover the whole text, none for an empty paragraph
     */
    QVector<GoogleDocRun> runs;
};

struct CORE_LIBRARY_EXPORT GoogleDocContent {
    enum class Problem {
        None,
        /**
         * @brief Not a DOCX file or a Google Docs document
         */
        Unreadable,
        Table,
        /**
         * @brief Image, page break, footnote, smart chip or another element that is not text
         */
        Object,
        /**
         * @brief Suggested changes are waiting for a review
         */
        Suggestion,
    };

    Problem problem = Problem::None;
    QString revisionId;
    QVector<GoogleDocParagraph> paragraphs;

    bool isValid() const;
    /**
     * @brief Text of the body as Google Docs keeps it, without the last new line
     */
    QString text() const;
};

/**
 * @brief Paragraphs of a DOCX file made by the DOCX exporter, as Google Docs gets them on import
 */
CORE_LIBRARY_EXPORT GoogleDocContent googleDocContentFromDocx(const QByteArray& _docx);

/**
 * @brief Paragraphs of the body of a document resource returned by documents.get
 */
CORE_LIBRARY_EXPORT GoogleDocContent googleDocContentFromJson(const QJsonObject& _document);

struct CORE_LIBRARY_EXPORT GoogleDocUpdate {
    /**
     * @brief Requests for documents.batchUpdate, text changes first (from the end of the document,
     *        so the indexes stay valid), then the styles with the indexes of the new text
     */
    QJsonArray requests;
    int textEdits = 0;
    int restyledParagraphs = 0;

    bool isEmpty() const;
};

/**
 * @brief Requests that turn the current Doc into the target. Paragraphs which have not changed are
 *        not touched, a changed paragraph gets the smallest edits that make its text.
 */
CORE_LIBRARY_EXPORT GoogleDocUpdate googleDocUpdate(const GoogleDocContent& _current,
                                                    const GoogleDocContent& _target);

} // namespace BusinessLayer

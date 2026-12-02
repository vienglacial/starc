#pragma once

#include <QObject>

class QUuid;
class QWidget;

namespace ManagementLayer {

class GoogleAuthManager;
class ProjectManager;

/**
 * @brief Google Docs bridge for screenplays
 *
 * Push: the screenplay is exported as DOCX and uploaded as a Google Doc with the page layout into
 * the "Jenny Script/<project>" folder, next pushes update the same Doc. Before an update the Doc
 * text is compared with the text of the last sync to not overwrite edits made in Google Docs.
 * An update changes only the edited parts of the Doc with the Google Docs API, so the comments of
 * the readers keep their place; the whole Doc is replaced only when the user agrees to it.
 * Live sync: when it is on for a screenplay, its changes are pushed that way a few seconds after
 * the typing stops. It turns itself off when somebody changes the text of the Doc.
 * Pull: the Doc is exported as DOCX, read by ScreenplayGoogleDocImporter and added as a new draft.
 * A Doc pushed by an older version holds Fountain text and is still pulled as Fountain.
 * Title page, logline, synopsis and treatment go to a second Doc in the same folder, one way only.
 * While a project is open the app looks for changes in its Docs and offers to pull them.
 *
 * Mapping between a document and its Google Doc is kept in the application settings, the project
 * file is not changed.
 */
class GoogleDocsManager : public QObject
{
    Q_OBJECT

public:
    enum Action {
        Push = 0,
        Pull = 1,
        OpenInBrowser = 2,
        /**
         * @brief Turn live sync on or off
         */
        LiveSync = 3,
    };

    /**
     * @brief Is live sync on for the document, kept in the application settings
     */
    static bool isLiveSyncOn(const QUuid& _documentUuid);

public:
    GoogleDocsManager(QObject* _parent, QWidget* _parentWidget, ProjectManager* _projectManager);
    ~GoogleDocsManager() override;

    GoogleAuthManager* authManager() const;

    void handleAction(int _action, const QUuid& _documentUuid);

private:
    class Implementation;
    QScopedPointer<Implementation> d;
};

} // namespace ManagementLayer

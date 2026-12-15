#include "mcp_server.h"

#include "../project/project_manager.h"
#include "../update/update_info.h"

#include <business_layer/mcp/mcp_protocol.h>
#include <business_layer/mcp/screenplay_mcp_tools.h>
#include <business_layer/model/characters/character_model.h>
#include <business_layer/model/characters/characters_model.h>
#include <business_layer/model/locations/location_model.h>
#include <business_layer/model/locations/locations_model.h>
#include <business_layer/model/screenplay/screenplay_information_model.h>
#include <business_layer/model/screenplay/text/screenplay_text_model.h>
#include <business_layer/model/simple_text/simple_text_model.h>
#include <business_layer/model/structure/structure_model.h>
#include <business_layer/model/structure/structure_model_item.h>
#include <data_layer/storage/storage_facade.h>
#include <domain/document_object.h>

#include <QColor>
#include <QDateTime>
#include <QHash>
#include <QHostAddress>
#include <QJsonDocument>
#include <QPointer>
#include <QRandomGenerator>
#include <QTcpServer>
#include <QTcpSocket>

#include <functional>


namespace ManagementLayer {

using BusinessLayer::McpToolResult;

namespace {

/**
 * @brief Keys starting with "project" survive the settings reset, so Claude stays connected
 */
const QString kEnabledKey = QStringLiteral("project/claude-mcp/enabled");
const QString kTokenKey = QStringLiteral("project/claude-mcp/token");
const QString kPortKey = QStringLiteral("project/claude-mcp/port");
constexpr int kDefaultPort = 47813;

/**
 * @brief A socket buffer that grows past this is dropped
 */
constexpr int kMaxBufferSize = 17 * 1024 * 1024;

/**
 * @brief Snapshots taken before Claude edits a document: at most one per 20 minutes of editing,
 *        the last ten are kept
 */
constexpr qint64 kSnapshotIntervalSeconds = 20 * 60;
constexpr int kMaxSnapshots = 10;
const QColor kSnapshotColor(QStringLiteral("#d97757"));

McpToolResult error(const QString& _text)
{
    return { true, _text };
}

McpToolResult fromResult(const BusinessLayer::ScreenplayMcpTools::Result& _result)
{
    return { _result.isError, _result.text };
}

QString jsonText(const QJsonObject& _object)
{
    return QString::fromUtf8(QJsonDocument(_object).toJson(QJsonDocument::Indented));
}

} // namespace

class McpServer::Implementation
{
public:
    Implementation(McpServer* _q, ProjectManager* _projectManager);

    QString token() const;
    void startOrStop();
    void handleConnection();
    void handleData(QTcpSocket* _socket);

    McpToolResult callTool(const QString& _name, const QJsonObject& _arguments);

    /**
     * @brief Project documents
     */
    QVector<BusinessLayer::StructureModelItem*> items(Domain::DocumentObjectType _type) const;
    BusinessLayer::StructureModelItem* itemNamed(Domain::DocumentObjectType _type,
                                                 const QString& _name) const;
    BusinessLayer::ScreenplayTextModel* screenplay(const QJsonObject& _arguments,
                                                   bool _forEditing, QString* _error) const;

    /**
     * @brief Save the document as a draft before Claude changes it
     */
    void snapshotBeforeEdit(BusinessLayer::AbstractModel* _model);

    McpToolResult getProject() const;
    McpToolResult saveCharacter(const QJsonObject& _arguments);
    McpToolResult saveLocation(const QJsonObject& _arguments);

    McpServer* q = nullptr;
    ProjectManager* projectManager = nullptr;
    QTcpServer server;
    QHash<QTcpSocket*, QByteArray> buffers;
    QString errorString;
    mutable QString cachedToken;
    QHash<QUuid, QDateTime> lastSnapshots;
};

McpServer::Implementation::Implementation(McpServer* _q, ProjectManager* _projectManager)
    : q(_q)
    , projectManager(_projectManager)
{
}

QString McpServer::Implementation::token() const
{
    //
    // Kept in memory too: settings of a read only instance aren't saved, and a new token for each
    // request would lock Claude out
    //
    if (!cachedToken.isEmpty()) {
        return cachedToken;
    }

    auto value = settingsValue(kTokenKey).toString();
    if (value.isEmpty()) {
        QByteArray bytes(32, Qt::Uninitialized);
        for (auto& byte : bytes) {
            byte = static_cast<char>(QRandomGenerator::system()->bounded(256));
        }
        value = QString::fromLatin1(bytes.toHex());
        setSettingsValue(kTokenKey, value);
    }
    cachedToken = value;
    return value;
}

void McpServer::Implementation::startOrStop()
{
    const bool shouldListen = q->isEnabled();
    if (shouldListen == server.isListening()) {
        return;
    }

    if (!shouldListen) {
        server.close();
        for (auto socket : buffers.keys()) {
            socket->disconnectFromHost();
        }
        errorString.clear();
        emit q->stateChanged();
        return;
    }

    if (server.listen(QHostAddress::LocalHost, q->port())) {
        errorString.clear();
    } else {
        errorString = server.errorString();
    }
    emit q->stateChanged();
}

void McpServer::Implementation::handleConnection()
{
    while (server.hasPendingConnections()) {
        auto socket = server.nextPendingConnection();
        buffers.insert(socket, {});
        QObject::connect(socket, &QTcpSocket::readyRead, q, [this, socket] { handleData(socket); });
        QObject::connect(socket, &QTcpSocket::disconnected, q, [this, socket] {
            buffers.remove(socket);
            socket->deleteLater();
        });
    }
}

void McpServer::Implementation::handleData(QTcpSocket* _socket)
{
    auto& buffer = buffers[_socket];
    buffer += _socket->readAll();
    if (buffer.size() > kMaxBufferSize) {
        BusinessLayer::McpHttpResponse response;
        response.status = 413;
        _socket->write(response.toBytes());
        _socket->disconnectFromHost();
        return;
    }

    const BusinessLayer::McpProtocol protocol(
        QString::fromLatin1(AppUpdate::kVersion), token(),
        BusinessLayer::ScreenplayMcpTools::toolDefinitions(),
        BusinessLayer::ScreenplayMcpTools::serverInstructions(),
        [this](const QString& _name, const QJsonObject& _arguments) {
            return callTool(_name, _arguments);
        });

    for (;;) {
        const auto request = BusinessLayer::parseMcpHttpRequest(buffer);
        if (request.state == BusinessLayer::McpHttpRequest::State::Incomplete) {
            return;
        }
        if (request.state == BusinessLayer::McpHttpRequest::State::Bad) {
            BusinessLayer::McpHttpResponse response;
            response.status = 400;
            _socket->write(response.toBytes());
            _socket->disconnectFromHost();
            return;
        }

        buffer.remove(0, request.size);
        _socket->write(protocol.handleHttp(request).toBytes());
        if (request.headers.value("connection").toLower() == "close") {
            _socket->disconnectFromHost();
            return;
        }
    }
}

QVector<BusinessLayer::StructureModelItem*> McpServer::Implementation::items(
    Domain::DocumentObjectType _type) const
{
    QVector<BusinessLayer::StructureModelItem*> result;
    const auto structure = projectManager->projectStructure();
    if (structure == nullptr) {
        return result;
    }
    std::function<void(BusinessLayer::StructureModelItem*)> collect
        = [this, _type, &result, &collect](BusinessLayer::StructureModelItem* _item) {
              if (_item->type() == _type
                  && !projectManager->isDocumentInRecycleBin(_item->uuid())) {
                  result.append(_item);
              }
              for (int row = 0; row < _item->childCount(); ++row) {
                  collect(_item->childAt(row));
              }
          };
    for (int row = 0; row < structure->rowCount(); ++row) {
        collect(structure->itemForIndex(structure->index(row, 0)));
    }
    return result;
}

BusinessLayer::StructureModelItem* McpServer::Implementation::itemNamed(
    Domain::DocumentObjectType _type, const QString& _name) const
{
    const auto candidates = items(_type);
    for (const auto item : candidates) {
        if (item->name() == _name) {
            return item;
        }
    }
    for (const auto item : candidates) {
        if (item->name().compare(_name, Qt::CaseInsensitive) == 0) {
            return item;
        }
    }
    return nullptr;
}

BusinessLayer::ScreenplayTextModel* McpServer::Implementation::screenplay(
    const QJsonObject& _arguments, bool _forEditing, QString* _error) const
{
    const auto screenplayItems = items(Domain::DocumentObjectType::ScreenplayText);
    if (screenplayItems.isEmpty()) {
        *_error = QStringLiteral("The project has no screenplay.");
        return nullptr;
    }

    BusinessLayer::StructureModelItem* item = nullptr;
    const auto id = _arguments.value("screenplay_id").toString();
    if (id.isEmpty()) {
        if (screenplayItems.size() > 1) {
            *_error = QStringLiteral("The project has %1 screenplays, give screenplay_id (see "
                                     "get_project).")
                          .arg(screenplayItems.size());
            return nullptr;
        }
        item = screenplayItems.constFirst();
    } else {
        const QUuid uuid(id);
        for (const auto screenplayItem : screenplayItems) {
            if (screenplayItem->uuid() == uuid) {
                item = screenplayItem;
                break;
            }
        }
        if (item == nullptr) {
            *_error = QStringLiteral("There is no screenplay with id %1 (see get_project).").arg(id);
            return nullptr;
        }
    }

    if (_forEditing && item->isReadOnly()) {
        *_error = QStringLiteral("This screenplay is locked for editing in the app.");
        return nullptr;
    }

    auto model = qobject_cast<BusinessLayer::ScreenplayTextModel*>(
        projectManager->modelForDocument(item->uuid()));
    if (model == nullptr) {
        *_error = QStringLiteral("The screenplay could not be loaded.");
    }
    return model;
}

void McpServer::Implementation::snapshotBeforeEdit(BusinessLayer::AbstractModel* _model)
{
    if (_model == nullptr || _model->document() == nullptr) {
        return;
    }

    const auto documentUuid = _model->document()->uuid();
    const auto now = QDateTime::currentDateTime();
    if (const auto last = lastSnapshots.value(documentUuid);
        last.isValid() && last.secsTo(now) < kSnapshotIntervalSeconds) {
        return;
    }

    const auto item = projectManager->projectStructure()->itemForUuid(documentUuid);
    if (item == nullptr) {
        return;
    }

    //
    // Pending changes of the writer go into the snapshot (and into their own undo step)
    //
    _model->saveChanges();
    const auto name
        = McpServer::tr("Before Claude %1").arg(now.toString(QStringLiteral("dd/MM HH:mm")));
    projectManager->addDocumentDraft(documentUuid, name, _model->document()->content(),
                                     kSnapshotColor);
    lastSnapshots.insert(documentUuid, now);

    //
    // New drafts come first, so the oldest snapshots are at the end
    //
    QVector<QUuid> snapshots;
    for (const auto draft : item->drafts()) {
        if (!draft->isComparison() && draft->color().rgb() == kSnapshotColor.rgb()) {
            snapshots.append(draft->uuid());
        }
    }
    for (int index = snapshots.size() - 1; index >= kMaxSnapshots; --index) {
        projectManager->removeDocumentDraft(documentUuid, snapshots.at(index));
    }
}

McpToolResult McpServer::Implementation::getProject() const
{
    QJsonArray screenplays;
    for (const auto item : items(Domain::DocumentObjectType::ScreenplayText)) {
        auto model = qobject_cast<BusinessLayer::ScreenplayTextModel*>(
            projectManager->modelForDocument(item->uuid()));
        if (model == nullptr) {
            continue;
        }
        QJsonObject screenplay{
            { "id", item->uuid().toString(QUuid::WithoutBraces) },
            { "scenes", static_cast<int>(BusinessLayer::ScreenplayMcpTools::scenes(model).size()) },
            { "locked", item->isReadOnly() },
        };
        if (const auto information = model->informationModel(); information != nullptr) {
            screenplay["name"] = information->name();
            screenplay["logline"] = information->logline();
        }
        screenplays.append(screenplay);
    }

    QJsonArray characters;
    for (const auto item : items(Domain::DocumentObjectType::Character)) {
        characters.append(item->name());
    }
    QJsonArray locations;
    for (const auto item : items(Domain::DocumentObjectType::Location)) {
        locations.append(item->name());
    }

    return { false,
             jsonText({ { "project", projectManager->projectName() },
                        { "screenplays", screenplays },
                        { "characters", characters },
                        { "locations", locations } }) };
}

McpToolResult McpServer::Implementation::saveCharacter(const QJsonObject& _arguments)
{
    const auto name = _arguments.value("name").toString().trimmed();
    if (name.isEmpty()) {
        return error(QStringLiteral("name is empty."));
    }

    bool isCreated = false;
    auto item = itemNamed(Domain::DocumentObjectType::Character, name);
    if (item == nullptr) {
        const auto containers = items(Domain::DocumentObjectType::Characters);
        auto charactersModel = containers.isEmpty()
            ? nullptr
            : qobject_cast<BusinessLayer::CharactersModel*>(
                projectManager->modelForDocument(containers.constFirst()->uuid()));
        if (charactersModel == nullptr) {
            return error(QStringLiteral("The project has no list of characters."));
        }
        charactersModel->createCharacter(name);
        item = itemNamed(Domain::DocumentObjectType::Character, name);
        isCreated = true;
    }
    auto character = item == nullptr ? nullptr
                                     : qobject_cast<BusinessLayer::CharacterModel*>(
                                         projectManager->modelForDocument(item->uuid()));
    if (character == nullptr) {
        return error(QStringLiteral("The character could not be created or loaded."));
    }

    if (_arguments.contains("age")) {
        character->setAge(_arguments.value("age").toString());
    }
    if (_arguments.contains("short_description")) {
        character->setOneSentenceDescription(_arguments.value("short_description").toString());
    }
    if (_arguments.contains("long_description")) {
        character->setLongDescription(_arguments.value("long_description").toString());
    }
    if (const auto newName = _arguments.value("new_name").toString().trimmed();
        !newName.isEmpty() && newName != character->name()) {
        character->setName(newName);
    }
    return { false,
             isCreated ? QStringLiteral("Character %1 created.").arg(character->name())
                       : QStringLiteral("Character %1 saved.").arg(character->name()) };
}

McpToolResult McpServer::Implementation::saveLocation(const QJsonObject& _arguments)
{
    const auto name = _arguments.value("name").toString().trimmed();
    if (name.isEmpty()) {
        return error(QStringLiteral("name is empty."));
    }

    bool isCreated = false;
    auto item = itemNamed(Domain::DocumentObjectType::Location, name);
    if (item == nullptr) {
        const auto containers = items(Domain::DocumentObjectType::Locations);
        auto locationsModel = containers.isEmpty()
            ? nullptr
            : qobject_cast<BusinessLayer::LocationsModel*>(
                projectManager->modelForDocument(containers.constFirst()->uuid()));
        if (locationsModel == nullptr) {
            return error(QStringLiteral("The project has no list of locations."));
        }
        locationsModel->createLocation(name);
        item = itemNamed(Domain::DocumentObjectType::Location, name);
        isCreated = true;
    }
    auto location = item == nullptr ? nullptr
                                    : qobject_cast<BusinessLayer::LocationModel*>(
                                        projectManager->modelForDocument(item->uuid()));
    if (location == nullptr) {
        return error(QStringLiteral("The location could not be created or loaded."));
    }

    if (_arguments.contains("short_description")) {
        location->setOneSentenceDescription(_arguments.value("short_description").toString());
    }
    if (_arguments.contains("long_description")) {
        location->setLongDescription(_arguments.value("long_description").toString());
    }
    if (const auto newName = _arguments.value("new_name").toString().trimmed();
        !newName.isEmpty() && newName != location->name()) {
        location->setName(newName);
    }
    return { false,
             isCreated ? QStringLiteral("Location %1 created.").arg(location->name())
                       : QStringLiteral("Location %1 saved.").arg(location->name()) };
}

McpToolResult McpServer::Implementation::callTool(const QString& _name,
                                                  const QJsonObject& _arguments)
{
    using namespace BusinessLayer::ScreenplayMcpTools;

    const auto structure = projectManager->projectStructure();
    if (structure == nullptr || structure->rowCount() == 0) {
        return error(QStringLiteral("No project is open in Jenny Script. Ask the writer to open "
                                    "the project first."));
    }

    if (_name == QLatin1String("get_project")) {
        return getProject();
    }

    if (_name == QLatin1String("read_character") || _name == QLatin1String("read_location")) {
        const bool isCharacter = _name == QLatin1String("read_character");
        const auto name = _arguments.value("name").toString().trimmed();
        const auto item = itemNamed(isCharacter ? Domain::DocumentObjectType::Character
                                                : Domain::DocumentObjectType::Location,
                                    name);
        const auto model = item == nullptr ? nullptr : projectManager->modelForDocument(item->uuid());
        if (auto character = qobject_cast<BusinessLayer::CharacterModel*>(model)) {
            return { false,
                     jsonText({ { "name", character->name() },
                                { "age", character->age() },
                                { "short_description", character->oneSentenceDescription() },
                                { "long_description", character->longDescription() } }) };
        }
        if (auto location = qobject_cast<BusinessLayer::LocationModel*>(model)) {
            return { false,
                     jsonText({ { "name", location->name() },
                                { "short_description", location->oneSentenceDescription() },
                                { "long_description", location->longDescription() } }) };
        }
        return error(QStringLiteral("There is no %1 named \"%2\" (see get_project).")
                         .arg(isCharacter ? QStringLiteral("character") : QStringLiteral("location"),
                              name));
    }

    if (_name == QLatin1String("save_character")) {
        const auto result = saveCharacter(_arguments);
        if (!result.isError) {
            emit q->documentEdited(QStringLiteral("save_character"));
        }
        return result;
    }
    if (_name == QLatin1String("save_location")) {
        const auto result = saveLocation(_arguments);
        if (!result.isError) {
            emit q->documentEdited(QStringLiteral("save_location"));
        }
        return result;
    }

    //
    // Screenplay tools
    //
    const bool isReadOnly = _name == QLatin1String("read_screenplay")
        || _name == QLatin1String("read_synopsis");
    QString screenplayError;
    const auto model = screenplay(_arguments, !isReadOnly, &screenplayError);
    if (model == nullptr) {
        return error(screenplayError);
    }

    if (_name == QLatin1String("replace_text") || _name == QLatin1String("replace_scenes")
        || _name == QLatin1String("insert_scenes")) {
        snapshotBeforeEdit(model);
    } else if (_name == QLatin1String("set_synopsis")) {
        snapshotBeforeEdit(model->synopsisModel());
    }

    McpToolResult result;
    if (_name == QLatin1String("read_screenplay")) {
        result = { false,
                   readScreenplay(model, _arguments.value("from_scene").toInt(1),
                                  _arguments.value("to_scene").toInt(0)) };
    } else if (_name == QLatin1String("replace_text")) {
        result = fromResult(replaceText(model, _arguments.value("old_text").toString(),
                                        _arguments.value("new_text").toString(),
                                        _arguments.value("scene").toInt(0)));
    } else if (_name == QLatin1String("replace_scenes")) {
        result = fromResult(replaceScenes(model, _arguments.value("from_scene").toInt(0),
                                          _arguments.value("to_scene").toInt(0),
                                          _arguments.value("fountain").toString()));
    } else if (_name == QLatin1String("insert_scenes")) {
        result = fromResult(insertScenes(model, _arguments.value("after_scene").toInt(-1),
                                         _arguments.value("fountain").toString()));
    } else if (_name == QLatin1String("set_logline")) {
        if (model->informationModel() == nullptr) {
            return error(QStringLiteral("The screenplay has no information to change."));
        }
        model->informationModel()->setLogline(_arguments.value("logline").toString().trimmed());
        result = { false, QStringLiteral("Logline saved.") };
    } else if (_name == QLatin1String("read_synopsis") || _name == QLatin1String("set_synopsis")) {
        const auto synopsis = model->synopsisModel();
        if (synopsis == nullptr) {
            return error(QStringLiteral("The screenplay has no synopsis document."));
        }
        if (_name == QLatin1String("read_synopsis")) {
            const auto text = plainText(synopsis);
            result = { false, text.trimmed().isEmpty() ? QStringLiteral("The synopsis is empty.")
                                                       : text };
        } else {
            setPlainText(synopsis, _arguments.value("text").toString());
            result = { false, QStringLiteral("Synopsis saved.") };
        }
    } else {
        return error(QStringLiteral("Unknown tool: %1").arg(_name));
    }

    if (!isReadOnly && !result.isError) {
        emit q->documentEdited(_name);
    }
    return result;
}


// ****


McpServer::McpServer(ProjectManager* _projectManager, QObject* _parent)
    : QObject(_parent)
    , d(new Implementation(this, _projectManager))
{
    connect(&d->server, &QTcpServer::newConnection, this, [this] { d->handleConnection(); });
    d->startOrStop();
}

McpServer::~McpServer() = default;

bool McpServer::isEnabled() const
{
    return settingsValue(kEnabledKey, true).toBool();
}

void McpServer::setEnabled(bool _enabled)
{
    setSettingsValue(kEnabledKey, _enabled);
    d->startOrStop();
}

bool McpServer::isListening() const
{
    return d->server.isListening();
}

QString McpServer::errorString() const
{
    return d->errorString;
}

int McpServer::port() const
{
    const int port = settingsValue(kPortKey, kDefaultPort).toInt();
    return port > 0 && port < 65536 ? port : kDefaultPort;
}

QString McpServer::claudeCodeCommand() const
{
    return BusinessLayer::claudeCodeCommand(port(), d->token());
}

QByteArray McpServer::claudeDesktopBundle() const
{
    return BusinessLayer::claudeDesktopBundle(QString::fromLatin1(AppUpdate::kVersion), port(),
                                              d->token(),
                                              BusinessLayer::ScreenplayMcpTools::toolDefinitions());
}

} // namespace ManagementLayer

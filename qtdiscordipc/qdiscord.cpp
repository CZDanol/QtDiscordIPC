#include "qdiscord.h"

#include <QJsonDocument>
#include <QRandomGenerator64>
#include <QFile>
#include <QHttpMultiPart>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QDesktopServices>
#include <QUrlQuery>
#include <QMetaEnum>
#include <QRegularExpression>
#include <QSet>

struct MessageHeader {
    uint32_t opcode;
    uint32_t length;
};
static_assert(sizeof(MessageHeader) == 8);

static constexpr int defaultDiscordIpcTimeoutMs = 3000;
static constexpr int authorizationDiscordIpcTimeoutMs = 30000;
static const QString discordOauthRedirectUri = QStringLiteral("http://localhost:1337/callback");
static const QString discordOauthTokenUrl = QStringLiteral("https://discord.com/api/oauth2/token");

static QJsonValue sanitizedJsonValue(const QJsonValue &value) {
    static const QSet<QString> sensitiveKeys{
        "access_token", "refresh_token", "client_secret", "code"
    };

    if(value.isObject()) {
        QJsonObject obj = value.toObject();
        for(auto it = obj.begin(), end = obj.end(); it != end; ++it)
            it.value() = sensitiveKeys.contains(it.key()) ? QJsonValue("[redacted]") : sanitizedJsonValue(it.value());
        return obj;
    }

    if(value.isArray()) {
        QJsonArray arr = value.toArray();
        for(int i = 0; i < arr.size(); i++)
            arr[i] = sanitizedJsonValue(arr[i]);
        return arr;
    }

    return value;
}

double QDiscord::ipcToUIVolume(double v) {
    if(v <= 0)
        return 0;
    else if(v <= 100)
        return 17.362 * log(v) + 20.054;
    else
        return 144.86 * log(v) - 567.21;
}

double QDiscord::uiToIPCVolume(double v) {
    if(v <= 0)
        return 0;
    else if(v <= 100)
        return exp((v - 20.054) / 17.362);
    else
        return exp((v + 567.21) / 144.86);
}

QDiscord::QDiscord() {
    QObject::connect(&socket_, &QLocalSocket::errorOccurred, this, [this](const QLocalSocket::LocalSocketError &err) {
        qWarning() << "QDiscord socket error: " << static_cast<int>(err);
    });
    QObject::connect(&socket_, &QLocalSocket::disconnected, this, [this] {
        qDebug() << "Disconnected";
        if(connectionError_.isEmpty())
            connectionError_ = "DISCONNECTED";
        disconnect();
    });
    QObject::connect(&socket_, &QLocalSocket::readyRead, this, [this] {
        if(blockingRead_)
            return;

        readAndProcessMessages();
        if(socket_.bytesAvailable())
            qDebug() << "ASSERTION FAILED: bytes still available after read and process messages";
    });
}

QDiscord::~QDiscord() {
    for(const auto r: pendingReplies_)
        delete r;
}

bool QDiscord::connect(const QString &clientID, const QString &clientSecret) {
    connectionError_.clear();
    processing_++;
    const bool r = [&]() {
        if(clientID.isEmpty() || clientSecret.isEmpty()) {
            qDebug() << "Missing client ID or secret";
            connectionError_ = "ERR 0";
            return false;
        }

        static const QStringList scopes{"rpc", "identify"};

        if(!connectToIpc() || !performHandshake(clientID))
            return false;

        QJsonObject oauthData = loadOauthData();
        if(!oauthData["refresh_token"].isNull() && !refreshToken(oauthData, clientID, clientSecret, scopes))
            oauthData = {};

        if(authenticateStoredToken(oauthData))
            return true;

        if(!authorizeNewToken(oauthData, clientID, clientSecret, scopes))
            return false;

        if(!authenticateAccessToken(oauthData["access_token"].toString(), "auth_2")) {
            connectionError_ = "ERR 7";
            return false;
        }

        qDebug() << "Connection successful";
        return true;
    }();

    if(!r)
        disconnect();

    else {
        isConnected_ = true;
        connectionError_.clear();
        emit connected();
    }

    processing_--;
    return r;
}

bool QDiscord::connectToIpc() {
    for(int i = 0; i < 10; i++) {
        socket_.disconnectFromServer();
        socket_.connectToServer("discord-ipc-" + QString::number(i));
        qDebug() << "Trying to connect to Discord (" << i << ")";

        if(socket_.waitForConnected(defaultDiscordIpcTimeoutMs))
            break;
    }

    if(socket_.state() != QLocalSocket::ConnectedState) {
        qDebug() << "Connection failed";
        connectionError_ = "ERR 1";
        return false;
    }

    qDebug() << "Connected";
    return true;
}

bool QDiscord::performHandshake(const QString &clientID) {
    sendMessage(QJsonObject{
        {"v",         1},
        {"client_id", clientID},
    }, 0);

    const QDiscordMessage msg = readMessage();
    if(msg.json.isEmpty()) {
        qWarning() << "QDiscord - empty response" << msg.json;
        connectionError_ = "ERR 8";
        return false;
    }

    if(msg.json["cmd"] != "DISPATCH") {
        qWarning() << "QDiscord - unexpected message (expected DISPATCH)" << msg.json["cmd"];
        connectionError_ = "ERR 2";
        return false;
    }

    cdn_ = msg.data["config"]["cdn_host"].toString();
    return true;
}

bool QDiscord::refreshToken(QJsonObject &oauthData, const QString &clientID, const QString &clientSecret, const QStringList &scopes) {
    QUrlQuery query{
        {"client_id",     clientID},
        {"client_secret", clientSecret},
        {"refresh_token", oauthData["refresh_token"].toString()},
        {"scope",         scopes.join(' ')},
        {"grant_type",    "refresh_token"},
    };

    const bool refreshed = postOAuthTokenRequest(query, oauthData, "ERR 3", "REFRESH REQ");
    if(refreshed) {
        qDebug() << "Successfully refreshed token";
        saveOauthData(oauthData);
    }

    return refreshed;
}

bool QDiscord::authenticateStoredToken(const QJsonObject &oauthData) {
    if(oauthData["access_token"].isNull())
        return false;

    const bool authenticated = authenticateAccessToken(oauthData["access_token"].toString(), "auth_0");
    if(authenticated)
        qDebug() << "Connected through pre-stored token";

    return authenticated;
}

bool QDiscord::authorizeNewToken(QJsonObject &oauthData, const QString &clientID, const QString &clientSecret, const QStringList &scopes) {
    sendMessage(QJsonObject{
        {"cmd",   +CommandType::authorize},
        {"nonce", "auth_1"},
        {"args",  QJsonObject{
            {"client_id", clientID},
            {"scopes",    QJsonArray::fromStringList(scopes)}
        }},
    });

    const QDiscordMessage msg = readMessage(authorizationDiscordIpcTimeoutMs);
    if(msg.json["cmd"] != "AUTHORIZE" || msg.json["evt"] == "ERROR") {
        connectionError_ = "ERR 4";
        qWarning() << "AUTHORIZE ERROR" << sanitizedForLog(msg.json);
        return false;
    }

    QUrlQuery query{
        {"client_id",     clientID},
        {"client_secret", clientSecret},
        {"code",          msg.data["code"].toString()},
        {"scope",         scopes.join(' ')},
        {"redirect_uri",  discordOauthRedirectUri},
        {"grant_type",    "authorization_code"},
    };

    if(!postOAuthTokenRequest(query, oauthData, "ERR 5", "AUTH REQ"))
        return false;

    if(oauthData["access_token"].toString().isEmpty()) {
        connectionError_ = "ERR 6";
        qWarning() << "QDiscord failed to obtain access token";
        return false;
    }

    return saveOauthData(oauthData);
}

bool QDiscord::authenticateAccessToken(const QString &accessToken, const QString &nonce) {
    sendMessage(QJsonObject{
        {"cmd",   +CommandType::authenticate},
        {"nonce", nonce},
        {"args",  QJsonObject{
            {"access_token", accessToken}
        }},
    });

    const QDiscordMessage msg = readMessage();
    if(msg.json["cmd"] != "AUTHENTICATE" || msg.json["evt"] == "ERROR") {
        qWarning() << "AUTHENTICATE ERROR" << sanitizedForLog(msg.json);
        return false;
    }

    loadIdentityFromAuth(msg.json);
    return true;
}

bool QDiscord::postOAuthTokenRequest(const QUrlQuery &query, QJsonObject &oauthData, const QString &errorCode, const QString &logPrefix) {
    QNetworkAccessManager nm;
    QNetworkRequest req;
    req.setUrl(QUrl(discordOauthTokenUrl));
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/x-www-form-urlencoded");

    QNetworkReply *reply = nm.post(req, query.toString(QUrl::FullyEncoded).toUtf8());

    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);

    qDebug() << logPrefix << req.url();
    loop.exec();

    const QByteArray body = reply->readAll();
    const QNetworkReply::NetworkError error = reply->error();
    const QString errorString = reply->errorString();
    reply->deleteLater();

    if(error != QNetworkReply::NoError) {
        connectionError_ = errorCode;
        qWarning() << "QDiscord OAuth network error" << logPrefix << errorString << body;
        return false;
    }

    oauthData = QJsonDocument::fromJson(body).object();
    return true;
}

QJsonObject QDiscord::loadOauthData() const {
    QFile oauthFile("discordOauth.json");
    if(!oauthFile.exists())
        return {};

    if(!oauthFile.open(QIODevice::ReadOnly)) {
        qWarning() << "QDiscord could not read discordOauth.json" << oauthFile.errorString();
        return {};
    }

    return QJsonDocument::fromJson(oauthFile.readAll()).object();
}

bool QDiscord::saveOauthData(const QJsonObject &oauthData) const {
    QFile oauthFile("discordOauth.json");
    if(!oauthFile.open(QIODevice::WriteOnly)) {
        qWarning() << "QDiscord could not write discordOauth.json" << oauthFile.errorString();
        return false;
    }

    oauthFile.write(QJsonDocument(oauthData).toJson(QJsonDocument::Compact));
    return true;
}

void QDiscord::loadIdentityFromAuth(const QJsonObject &msg) {
    userID_ = msg["data"]["user"]["id"].toString();
}

QJsonObject QDiscord::sanitizedForLog(QJsonObject packet) {
    return sanitizedJsonValue(packet).toObject();
}

void QDiscord::disconnect() {
    const bool wasConnected = isConnected_;

    socket_.disconnectFromServer();
    isConnected_ = false;
    userID_.clear();

    if(wasConnected)
        emit disconnected();
}

QDiscordReply *QDiscord::sendCommand(const QString &command, const QJsonObject &args, const QJsonObject &msgOverrides) {
    const QString nonce = QStringLiteral("%1:%2").arg(QString::number(nonceCounter_++), QString::number(QRandomGenerator64::global()->generate()));
    QJsonObject message{
        {"cmd",   command},
        {"args",  args},
        {"nonce", nonce}
    };

    for(auto it = msgOverrides.begin(), end = msgOverrides.end(); it != end; it++)
        message[it.key()] = it.value();

    sendMessage(message);

    QDiscordReply *r = new QDiscordReply(nonce);
    pendingReplies_.insert(nonce, r);
    return r;
}

QImage QDiscord::getUserAvatar(const QString &userId, const QString &avatarId) {
    if(QImage * img = avatarsCache_.object(avatarId))
        return *img;

    const QString url = QStringLiteral("https://%1/avatars/%2/%3.png").arg(cdn_, userId, avatarId);
    QNetworkReply *r = netMgr_.get(QNetworkRequest(QUrl(url)));
    QObject::connect(r, &QNetworkReply::finished, this, [this, r, avatarId] {
        const QImage img = QImage::fromData(r->readAll());
        r->deleteLater();
        avatarsCache_.insert(avatarId, new QImage(img));
        emit avatarReady(avatarId, img);
    });

    return {};
}

QDiscordMessage QDiscord::readMessage(int timeoutMs) {
    const QByteArray headerBA = blockingReadBytes(sizeof(MessageHeader), timeoutMs);
    if(headerBA.isNull()) {
        qDebug() << "Empty json message";
        return {};
    }

    const MessageHeader &header = *reinterpret_cast<const MessageHeader *>(headerBA.data());

    const QByteArray data = blockingReadBytes(static_cast<int>(header.length), timeoutMs);

    QJsonParseError err;
    QDiscordMessage result = QDiscordMessage::fromJson(QJsonDocument::fromJson(data, &err).object(), static_cast<int>(header.opcode));

    if(err.error != QJsonParseError::NoError)
        qWarning() << "QDiscord - failed to parse message\n\n" << data;

    qDebug() << "<<<<< RECV\n" << header.opcode << header.length << sanitizedForLog(result.json) << "\n";

    return result;
}

void QDiscord::sendMessage(const QJsonObject &packet, int opCode) {
    const QByteArray payload = QJsonDocument(packet).toJson(QJsonDocument::Compact);

    qDebug() << ">>>>> SEND\n" << opCode << payload.length() << sanitizedForLog(packet) << "\n";

    MessageHeader header;
    header.opcode = static_cast<uint32_t>(opCode);
    header.length = static_cast<uint32_t>(payload.length());

    socket_.write(QByteArray::fromRawData(reinterpret_cast<const char *>(&header), sizeof(MessageHeader)));
    socket_.write(payload);
}

void QDiscord::processMessage(const QDiscordMessage &msg) {
    if(QDiscordReply *r = pendingReplies_.take(msg.nonce)) {
        emit r->finished(msg);
        r->deleteLater();
        return;
    }

    emit messageReceived(msg);
}

QByteArray QDiscord::blockingReadBytes(int bytes, int timeoutMs) {
    blockingRead_++;
    processing_++;
    while(socket_.bytesAvailable() < bytes) {
        if(!socket_.waitForReadyRead(timeoutMs > 0 ? timeoutMs : defaultDiscordIpcTimeoutMs)) {
            qWarning() << "QDiscord - waitForReadyRead timeout" << socket_.bytesAvailable();
            processing_--;
            blockingRead_--;
            return {};
        }
    }
    processing_--;
    blockingRead_--;

    return socket_.read(bytes);
}

void QDiscord::readAndProcessMessages() {
    while(socket_.bytesAvailable())
        processMessage(readMessage());
}

QString operator +(QDiscord::CommandType ct) {
    static const QHash<int, QString> ht = [] {
        const auto me = QMetaEnum::fromType<QDiscord::CommandType>();
        const auto cnt = me.keyCount();

        QHash<int, QString> r;
        r.reserve(cnt);

        const QRegularExpression regex("([A-Z])");

        for(int i = 0; i < cnt; i++) {
            QString str = me.key(i);
            str.replace(regex, "_\\1"); // Add _ underscore before every capitalized letter (guildStatus -> guild_Status)
            str = str.toUpper(); // Convert all to uppercase (guild_Status -> GUILD_STATUS)

            r.insert(me.value(i), str);
        }

        return r;
    }();
    return ht.value(int(ct));
}

#include "PlexBackend.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QSslError>
#include <QUrlQuery>
#include <QCoreApplication>
#include <QSysInfo>
#include <QUuid>
#include <QSet>
#include <QVariantList>
#include <QVariantMap>
#include <QDebug>
#include <QDateTime>
#include <QRandomGenerator>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/bio.h>

static const QString PLEX_TV = QStringLiteral("https://plex.tv");

// Auth logging helpers.  plex.tv issues JWTs while PMS only accepts opaque
// per-server tokens, so "which kind of token did we end up with" is the single
// most useful thing to see in a bug report — and it can be logged safely.
// tokenShape reports the kind and length only, midTail reduces a machine ID to
// its last four characters, which is enough to correlate lines.  Neither ever
// emits credential material; keep it that way if you add call sites.
static QString tokenShape(const QString &t) {
    if (t.isEmpty()) return QStringLiteral("<empty>");
    return QStringLiteral("%1 len=%2")
        .arg(t.startsWith(QLatin1String("eyJ")) ? QStringLiteral("JWT")
                                                : QStringLiteral("opaque"),
             QString::number(t.size()));
}

static QString midTail(const QString &mid) {
    if (mid.isEmpty()) return QStringLiteral("<empty>");
    return QStringLiteral("…") + mid.right(4);
}

static const QSet<QString> kSupportedLibraryTypes = {"movie", "show", "clip"};

#ifdef Q_OS_MAC
static const QString kPlexPlatform = QStringLiteral("macOS");
#else
static const QString kPlexPlatform = QStringLiteral("Linux");
#endif

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

PlexBackend::PlexBackend(const QString &appRoot, const QString &dataRoot, QObject *parent)
    : QObject(parent)
    , m_appRoot(appRoot)
    , m_dataRoot(dataRoot)
    , m_nam(new QNetworkAccessManager(this))
    , m_pollTimer(new QTimer(this))
{
    m_pollTimer->setInterval(2000);
    connect(m_pollTimer, &QTimer::timeout, this, &PlexBackend::pollPinTick);
}

// ---------------------------------------------------------------------------
// File I/O
// ---------------------------------------------------------------------------

QJsonObject PlexBackend::loadAuth() const {
    QFile f(m_dataRoot + "/plex_auth.json");
    if (f.open(QIODevice::ReadOnly)) {
        QJsonParseError err;
        auto doc = QJsonDocument::fromJson(f.readAll(), &err);
        if (err.error == QJsonParseError::NoError && doc.isObject())
            return doc.object();
    }
    return {};
}

void PlexBackend::saveAuth(const QJsonObject &auth) const {
    QFile f(m_dataRoot + "/plex_auth.json");
    if (!f.open(QIODevice::WriteOnly)) {
        qWarning("[PlexBackend] Could not write plex_auth.json: %s", qPrintable(f.errorString()));
        return;
    }
    f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    f.write(QJsonDocument(auth).toJson(QJsonDocument::Indented));
    f.close();
}

QJsonObject PlexBackend::loadConfig() const {
    QFile f(m_dataRoot + "/config.json");
    if (f.open(QIODevice::ReadOnly)) {
        QJsonParseError err;
        auto doc = QJsonDocument::fromJson(f.readAll(), &err);
        if (err.error == QJsonParseError::NoError && doc.isObject())
            return doc.object();
    }
    return {};
}

void PlexBackend::saveConfig(const QJsonObject &cfg) const {
    QFile f(m_dataRoot + "/config.json");
    if (!f.open(QIODevice::WriteOnly)) return;
    f.write(QJsonDocument(cfg).toJson(QJsonDocument::Indented));
}

// ---------------------------------------------------------------------------
// Plex HTTP helpers
// ---------------------------------------------------------------------------

QString PlexBackend::clientId() const {
    if (!m_clientId.isEmpty()) return m_clientId;
    QJsonObject auth = loadAuth();
    QString id = auth["client_identifier"].toString();
    if (id.isEmpty()) {
        id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        QJsonObject a = auth;
        a["client_identifier"] = id;
        saveAuth(a);
    }
    const_cast<PlexBackend*>(this)->m_clientId = id;
    return id;
}

QNetworkRequest PlexBackend::plexRequest(const QUrl &url, const QString &token) const {
    QNetworkRequest req(url);
    req.setRawHeader("Accept", "application/json");
    req.setRawHeader("X-Plex-Client-Identifier", clientId().toLatin1());
    req.setRawHeader("X-Plex-Product", "240-MP");
    req.setRawHeader("X-Plex-Version", QCoreApplication::applicationVersion().toLatin1());
    req.setRawHeader("X-Plex-Platform", kPlexPlatform.toLatin1());
    req.setRawHeader("X-Plex-Device", "240-MP");
    req.setRawHeader("X-Plex-Device-Name", QSysInfo::machineHostName().toLatin1());
    if (!token.isEmpty())
        req.setRawHeader("X-Plex-Token", token.toLatin1());
    return req;
}

void PlexBackend::ignoreSslErrors(QNetworkReply *reply) {
    connect(reply, &QNetworkReply::sslErrors, reply,
            [reply](const QList<QSslError> &errors) {
        // Only relax verification for Plex's LAN direct addresses. The *.plex.direct
        // wildcard cert is Let's Encrypt-signed but may fail on systems with an
        // incomplete CA bundle (e.g. RPi OS Lite without ca-certificates). Suppress
        // only the chain-verification errors we expect for that host — not globally.
        if (!reply->url().host().endsWith(QStringLiteral(".plex.direct")))
            return;
        static const QSet<QSslError::SslError> kExpected = {
            QSslError::UnableToGetLocalIssuerCertificate,
            QSslError::UnableToVerifyFirstCertificate,
            QSslError::SelfSignedCertificateInChain,
        };
        QList<QSslError> allowed;
        for (const QSslError &e : errors)
            if (kExpected.contains(e.error())) allowed.append(e);
        if (!allowed.isEmpty())
            reply->ignoreSslErrors(allowed);
    });
}

QNetworkReply *PlexBackend::plexGet(const QUrl &url, const QString &token) {
    auto *reply = m_nam->get(plexRequest(url, token));
    ignoreSslErrors(reply);
    return reply;
}

QNetworkReply *PlexBackend::plexPost(const QUrl &url, const QString &token) {
    auto *reply = m_nam->post(plexRequest(url, token), QByteArray{});
    ignoreSslErrors(reply);
    return reply;
}

QNetworkReply *PlexBackend::plexPut(const QUrl &url, const QString &token) {
    auto *reply = m_nam->put(plexRequest(url, token), QByteArray{});
    ignoreSslErrors(reply);
    return reply;
}

QNetworkReply *PlexBackend::plexDelete(const QUrl &url, const QString &token) {
    auto *reply = m_nam->deleteResource(plexRequest(url, token));
    ignoreSslErrors(reply);
    return reply;
}

QNetworkReply *PlexBackend::plexPostJson(const QUrl &url, const QString &token,
                                          const QByteArray &body) {
    QNetworkRequest req = plexRequest(url, token);
    req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = m_nam->post(req, body);
    ignoreSslErrors(reply);
    return reply;
}

// ---------------------------------------------------------------------------
// JWT key management
// ---------------------------------------------------------------------------

QByteArray PlexBackend::generateAndSaveKeyPair(const QString &keyId) {
    EVP_PKEY_CTX *pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    EVP_PKEY_keygen_init(pctx);
    EVP_PKEY *pkey = nullptr;
    EVP_PKEY_keygen(pctx, &pkey);
    EVP_PKEY_CTX_free(pctx);

    // Save private key as PEM
    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
    BUF_MEM *bptr = nullptr;
    BIO_get_mem_ptr(bio, &bptr);
    QByteArray pemData(bptr->data, static_cast<int>(bptr->length));
    BIO_free(bio);

    QFile keyFile(m_dataRoot + "/plex_key.pem");
    if (keyFile.open(QIODevice::WriteOnly)) {
        keyFile.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        keyFile.write(pemData);
        keyFile.close();
    } else {
        qWarning("[PlexBackend] Could not write plex_key.pem: %s",
                 qPrintable(keyFile.errorString()));
    }

    // Export 32-byte raw public key for JWK
    size_t pubLen = 32;
    unsigned char pub[32];
    EVP_PKEY_get_raw_public_key(pkey, pub, &pubLen);
    EVP_PKEY_free(pkey);

    QString x = QByteArray(reinterpret_cast<const char*>(pub), 32)
                .toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);

    QJsonObject jwk;
    jwk["kty"] = "OKP";
    jwk["crv"] = "Ed25519";
    jwk["x"]   = x;
    jwk["kid"] = keyId;
    jwk["alg"] = "EdDSA";

    QJsonObject body;
    body["jwk"] = jwk;
    return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

EVP_PKEY *PlexBackend::loadPrivateKey() const {
    QFile f(m_dataRoot + "/plex_key.pem");
    if (!f.open(QIODevice::ReadOnly)) return nullptr;
    QByteArray pem = f.readAll();
    BIO *bio = BIO_new_mem_buf(pem.constData(), pem.size());
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    return pkey;
}

// ---------------------------------------------------------------------------
// JWT building + signing
// ---------------------------------------------------------------------------

QString PlexBackend::buildDeviceJwt(EVP_PKEY *key, const QString &keyId,
                                     const QString &nonce) const {
    qint64 now = QDateTime::currentSecsSinceEpoch();

    QJsonObject header;
    header["alg"] = "EdDSA";
    header["kid"] = keyId;
    header["typ"] = "JWT";

    QJsonObject payload;
    payload["aud"] = "plex.tv";
    payload["iss"] = clientId();
    payload["iat"] = now;
    payload["exp"] = now + 3600;
    if (!nonce.isEmpty()) {
        payload["nonce"] = nonce;
        payload["scope"] = "username,friendly_name";
    }

    auto b64url = [](const QByteArray &data) {
        return data.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    };

    QByteArray headerB64  = b64url(QJsonDocument(header).toJson(QJsonDocument::Compact));
    QByteArray payloadB64 = b64url(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    QByteArray sigInput   = headerB64 + '.' + payloadB64;

    EVP_MD_CTX *mdctx = EVP_MD_CTX_new();
    EVP_DigestSignInit(mdctx, nullptr, nullptr, nullptr, key);
    size_t sigLen = 64;
    unsigned char sig[64];
    EVP_DigestSign(mdctx, sig, &sigLen,
                   reinterpret_cast<const unsigned char*>(sigInput.constData()), sigInput.size());
    EVP_MD_CTX_free(mdctx);

    QByteArray sigB64 = b64url(QByteArray(reinterpret_cast<const char*>(sig), sigLen));
    return QString::fromLatin1(sigInput + '.' + sigB64);
}

qint64 PlexBackend::jwtExpClaim(const QString &jwt) {
    QStringList parts = jwt.split('.');
    if (parts.size() < 2) return 0;
    QByteArray payload = QByteArray::fromBase64(
        parts[1].toLatin1(),
        QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    QJsonObject obj = QJsonDocument::fromJson(payload).object();
    return static_cast<qint64>(obj["exp"].toDouble());
}

QString PlexBackend::jwtUserIdClaim(const QString &jwt) {
    QStringList parts = jwt.split('.');
    if (parts.size() < 2) return {};
    QByteArray payload = QByteArray::fromBase64(
        parts[1].toLatin1(),
        QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals);
    QJsonObject obj = QJsonDocument::fromJson(payload).object();
    int id = obj["user"].toObject()["id"].toInt();
    return id > 0 ? QString::number(id) : QString{};
}

// ---------------------------------------------------------------------------
// JWT refresh + startup check
// ---------------------------------------------------------------------------

void PlexBackend::refreshJwt(std::function<void(bool ok)> callback) {
    if (m_refreshInFlight) { callback(false); return; }
    m_refreshInFlight = true;

    // Step 1: get nonce
    auto *nonceReply = plexGet(QUrl(PLEX_TV + "/api/v2/auth/nonce"), {});
    connect(nonceReply, &QNetworkReply::finished, this, [this, nonceReply, callback]() {
        nonceReply->deleteLater();
        if (nonceReply->error() != QNetworkReply::NoError) {
            qWarning("[PlexBackend] JWT refresh: nonce request failed");
            m_refreshInFlight = false;
            callback(false);
            return;
        }
        QString nonce = QJsonDocument::fromJson(nonceReply->readAll())
                        .object()["nonce"].toString();
        if (nonce.isEmpty()) {
            qWarning("[PlexBackend] JWT refresh: empty nonce");
            m_refreshInFlight = false;
            callback(false);
            return;
        }

        // Step 2: sign device JWT with nonce
        QJsonObject auth = loadAuth();
        QString kid = auth["jwt_key_id"].toString();
        EVP_PKEY *pkey = loadPrivateKey();
        if (!pkey || kid.isEmpty()) {
            qWarning("[PlexBackend] JWT refresh: no private key or key ID");
            if (pkey) EVP_PKEY_free(pkey);
            m_refreshInFlight = false;
            callback(false);
            return;
        }
        QString deviceJwt = buildDeviceJwt(pkey, kid, nonce);
        EVP_PKEY_free(pkey);

        // Step 3: exchange for Plex JWT
        QJsonObject body;
        body["jwt"] = deviceJwt;
        auto *tokenReply = plexPostJson(
            QUrl(PLEX_TV + "/api/v2/auth/token"), {},
            QJsonDocument(body).toJson(QJsonDocument::Compact));
        connect(tokenReply, &QNetworkReply::finished, this, [this, tokenReply, callback]() {
            tokenReply->deleteLater();
            m_refreshInFlight = false;
            if (tokenReply->error() != QNetworkReply::NoError) {
                qWarning("[PlexBackend] JWT refresh: token exchange failed: %s",
                         qPrintable(tokenReply->errorString()));
                callback(false);
                return;
            }
            QString newJwt = QJsonDocument::fromJson(tokenReply->readAll())
                             .object()["auth_token"].toString();
            if (newJwt.isEmpty()) {
                qWarning("[PlexBackend] JWT refresh: empty token in response");
                callback(false);
                return;
            }
            qint64 exp = jwtExpClaim(newJwt);
            QJsonObject a = loadAuth();
            a["auth_token"] = newJwt;
            a["jwt_exp"]    = exp;
            QString uid = jwtUserIdClaim(newJwt);
            if (!uid.isEmpty()) a["account_user_id"] = uid;
            saveAuth(a);
            qDebug("[PlexBackend] JWT refreshed, exp=%lld", static_cast<long long>(exp));
            callback(true);
        });
    });
}

void PlexBackend::checkAndRefreshOnStartup(std::function<void()> callback) {
    QJsonObject auth = loadAuth();
    QString token = auth["auth_token"].toString();

    if (token.isEmpty()) {
        callback();
        return;
    }

    bool hasKey = QFile::exists(m_dataRoot + "/plex_key.pem");

    if (!hasKey) {
        // Legacy token present but no key — run silent migration
        migrateLegacyToken(callback);
        return;
    }

    // Check expiry
    qint64 exp = static_cast<qint64>(auth["jwt_exp"].toDouble());
    if (exp == 0) exp = jwtExpClaim(token);
    qint64 now = QDateTime::currentSecsSinceEpoch();

    // After the JWT is confirmed valid (fresh or freshly refreshed), verify the
    // device is still registered with plex.tv. A 401 from the resources endpoint
    // means the device was deauthorized via the Plex admin UI. Check runs once
    // per session; subsequent load_libraries calls skip it via m_deviceVerified.
    auto proceed = [this, callback]() {
        if (m_deviceVerified) { callback(); return; }
        auto *reply = plexGet(QUrl(PLEX_TV + "/api/v2/resources"), accountToken());
        connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
            reply->deleteLater();
            int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status == 401) {
                qWarning("[PlexBackend] Device no longer authorized — triggering reauth");
                emit authRevoked();
                return;
            }
            m_deviceVerified = true;
            callback();
        });
    };

    if (exp == 0 || now >= exp - 86400) {
        // Expired or within 24h — refresh proactively, then verify
        refreshJwt([proceed](bool) { proceed(); });
    } else {
        proceed();
    }
}

void PlexBackend::migrateLegacyToken(std::function<void()> callback) {
    QString token = accountToken();
    if (token.isEmpty()) { callback(); return; }

    qDebug("[PlexBackend] Migrating legacy token to JWT");
    QString kid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QByteArray jwkBody = generateAndSaveKeyPair(kid);

    // Save kid immediately so refreshJwt can find it even if we restart
    QJsonObject auth = loadAuth();
    auth["jwt_key_id"] = kid;
    saveAuth(auth);

    // Register public key with existing legacy token
    auto *regReply = plexPostJson(QUrl(PLEX_TV + "/api/v2/auth/jwk"), token, jwkBody);
    connect(regReply, &QNetworkReply::finished, this, [this, regReply, callback]() {
        regReply->deleteLater();
        int status = regReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (regReply->error() != QNetworkReply::NoError && status != 422) {
            // 422 = key already registered (e.g. retried) — still proceed with refresh
            qWarning("[PlexBackend] Migration: JWK registration failed (%d), will retry next launch",
                     status);
            callback();
            return;
        }
        qDebug("[PlexBackend] Migration: JWK registered, fetching first JWT");
        refreshJwt([callback](bool) { callback(); });
    });
}

// ---------------------------------------------------------------------------
// 498 retry helper
// ---------------------------------------------------------------------------

void PlexBackend::handle498(std::function<void()> retryOp) {
    if (m_refreshInFlight) {
        // A refresh is already running; once it finishes it will call the retry
        // via the original invoker. This call is a no-op to avoid stacking retries.
        return;
    }
    refreshJwt([this, retryOp](bool ok) {
        if (ok) retryOp();
        else emit authRevoked();
    });
}

// ---------------------------------------------------------------------------
// Auth state accessors
// ---------------------------------------------------------------------------

QString PlexBackend::serverUrl() const {
    return loadAuth()["active_server_uri"].toString();
}

QString PlexBackend::serverToken() const {
    QJsonObject auth = loadAuth();
    QString mid = auth["active_server_machine_id"].toString();
    if (mid.isEmpty()) return accountToken();

    // Managed user: their per-server token takes precedence
    QJsonObject managed = auth["managed_user_tokens"].toObject();
    if (!managed.isEmpty() && managed.contains(mid))
        return managed[mid].toString();

    // Owner: pre-swapped token stored at activateUser time
    QJsonObject ust = auth["user_server_tokens"].toObject();
    if (ust.contains(mid))
        return ust[mid].toString();

    return accountToken();
}

// The subset of a plex.tv Home user we persist and hand to QML. Single definition
// so the link-time fetch and the live PIN-flag check cannot drift apart.
QJsonObject PlexBackend::homeUserEntry(const QJsonObject &u) {
    QJsonObject entry;
    entry["id"]      = QString::number(u["id"].toInt());
    entry["uuid"]    = u["uuid"].toString();
    entry["title"]   = u["title"].toString(u["username"].toString()).toUpper();
    entry["managed"] = u["managed"].toBool();
    // "protected" means the profile has a PIN. Authoritative for prompting;
    // see activateUser for why it is re-read live rather than trusted from cache.
    entry["protected"] = u["protected"].toBool();
    entry["admin"]     = u["admin"].toBool();
    return entry;
}

QJsonObject PlexBackend::cachedUser(const QString &userId) const {
    for (const auto &v : loadAuth()["users"].toArray()) {
        if (v.toObject()["id"].toString() == userId) return v.toObject();
    }
    return {};
}

bool PlexBackend::isAccountOwner(const QString &userId) const {
    QString aid = loadAuth()["account_user_id"].toString();
    return !aid.isEmpty() && aid == userId;
}

// Reports whether a switch response is plex.tv refusing the switch for want of a
// PIN.  Error code 1041 ("A valid PIN is required to perform this action") covers
// both "the profile is PIN-protected and you sent none" and "that PIN was wrong".
//
// A 403 with no code we recognise is treated as a PIN refusal too, since that is
// what a forbidden switch has meant in every report so far — but a bare 401 is
// not: that is an invalid account token, and prompting for a PIN would send the
// user down the wrong path entirely.
static bool switchNeedsPin(int status, const QByteArray &body) {
    if (status != 401 && status != 403) return false;

    QJsonArray errors = QJsonDocument::fromJson(body).object()["errors"].toArray();
    for (const auto &ev : errors)
        if (ev.toObject()["code"].toInt() == 1041) return true;

    return status == 403 && errors.isEmpty();
}

// Single consolidated user-switch path.  All three public callers (select_user,
// reauth_select_user, applyCurrentUserSetting) delegate here and supply a callback
// that handles the caller-specific signal and any post-switch state writes.
//
// pin is empty on the first attempt and only set when the caller is retrying after
// userPinRequired.  It goes on the wire and is never written to disk.
void PlexBackend::activateUser(const QString &userId, const QString &pin,
                                std::function<void(const QVariantList &)> callback) {
    QJsonObject user = cachedUser(userId);
    if (user.isEmpty()) { emit errorOccurred("USER NOT FOUND"); return; }

    m_pendingPinUserId.clear();   // re-armed below if this attempt is refused

    // Retrying with a PIN in hand: the gate has already been answered.
    if (!pin.isEmpty()) { performUserSwitch(userId, pin, callback); return; }

    // Honour the profile's own PIN gate before asking plex.tv to switch. plex.tv
    // only *validates* a PIN when one is supplied — on many accounts it will
    // happily switch into a "PIN Required" profile when none is sent — so this
    // flag is what makes the parental control mean anything, and it is what every
    // other Plex client prompts on. A supplied PIN is still checked server-side,
    // so this is a gate, not a pretence.
    //
    // Read it live rather than from plex_auth.json: the cached copy is written at
    // link time, so a PIN added in Plex afterwards would be silently ignored (and
    // a PIN removed would prompt forever). A switch is an explicit, infrequent
    // action that already costs two round trips, so one more is worth not having
    // a security gate depend on stale state. If the request fails we fall back to
    // the cached flag, and the 1041 refusal path still backstops us either way.
    auto *usersReply = plexGet(QUrl(PLEX_TV + "/api/v2/home/users"), accountToken());
    connect(usersReply, &QNetworkReply::finished, this,
            [this, usersReply, userId, user, callback]() {
        usersReply->deleteLater();

        bool isProtected = user["protected"].toBool();
        if (usersReply->error() == QNetworkReply::NoError) {
            QJsonArray fresh;
            for (const auto &v : QJsonDocument::fromJson(usersReply->readAll())
                                     .object()["users"].toArray()) {
                QJsonObject entry = homeUserEntry(v.toObject());
                if (entry["id"].toString() == userId)
                    isProtected = entry["protected"].toBool();
                fresh.append(entry);
            }
            // Keep the cache honest while we have the answer — this is also how
            // renamed, added and removed profiles get picked up.
            if (!fresh.isEmpty()) {
                QJsonObject a = loadAuth();
                a["users"] = fresh;
                saveAuth(a);
            }
        } else {
            qWarning().noquote() << "[PlexAuth] live PIN-flag check failed ("
                                 << usersReply->errorString()
                                 << ") — falling back to cached flag";
        }

        if (isProtected) {
            qWarning().noquote() << "[PlexAuth] profile is PIN-protected — prompting";
            m_pendingPinUserId = userId;
            emit userPinRequired(userId, false);
            return;
        }
        performUserSwitch(userId, QString(), callback);
    });
}

// The switch itself, split out so activateUser can gate on the PIN flag first.
void PlexBackend::performUserSwitch(const QString &userId, const QString &pin,
                                     std::function<void(const QVariantList &)> callback) {
    QJsonObject user = cachedUser(userId);
    if (user.isEmpty()) { emit errorOccurred("USER NOT FOUND"); return; }

    QString switchKey = user["uuid"].toString();
    if (switchKey.isEmpty()) switchKey = userId;
    QString masterToken = accountToken();
    bool owner = isAccountOwner(userId);

    QUrl switchUrl(PLEX_TV + "/api/v2/home/users/" + switchKey + "/switch");
    if (!pin.isEmpty()) {
        QUrlQuery pq;
        pq.addQueryItem("pin", pin);
        switchUrl.setQuery(pq);
    }
    bool hadPin = !pin.isEmpty();

    auto *switchReply = plexPost(switchUrl, masterToken);
    connect(switchReply, &QNetworkReply::finished, this,
            [this, switchReply, userId, masterToken, owner, hadPin, callback]() mutable {
        switchReply->deleteLater();
        int switchStatus = switchReply->attribute(
            QNetworkRequest::HttpStatusCodeAttribute).toInt();
        QByteArray switchBody = switchReply->readAll();

        // A PIN-protected profile refuses the switch outright.  Stop here rather
        // than falling through to the resource fetch: without a switch token the
        // owner's per-server tokens stay JWTs, PMS rejects every one of them, and
        // the failure only surfaces much later as an unexplained 401.
        if (switchNeedsPin(switchStatus, switchBody)) {
            qWarning().noquote() << "[PlexAuth] switch needs PIN — status=" << switchStatus
                                 << "retry=" << hadPin;
            // Park the user so a caller with no UI to prompt from (the
            // current_user_id setting) can hand off to Root.qml on module entry.
            // In-module callers prompt immediately and clear this on the retry.
            m_pendingPinUserId = userId;
            if (hadPin) emit errorOccurred("INCORRECT PIN");
            emit userPinRequired(userId, hadPin);
            return;
        }

        QString switchToken = masterToken;
        if (switchReply->error() == QNetworkReply::NoError) {
            QString t = QJsonDocument::fromJson(switchBody).object()["authToken"].toString();
            if (!t.isEmpty()) switchToken = t;
        }
        qWarning().noquote() << "[PlexAuth] switch status=" << switchStatus
                             << "token=" << tokenShape(switchToken)
                             << "differsFromMaster=" << (switchToken != masterToken);

        QUrl resUrl(PLEX_TV + "/api/v2/resources");
        QUrlQuery q;
        q.addQueryItem("includeHttps", "1");
        q.addQueryItem("includeRelay", "1");
        q.addQueryItem("includeIPv6", "1");
        resUrl.setQuery(q);
        auto *resReply = plexGet(resUrl, owner ? masterToken : switchToken);
        connect(resReply, &QNetworkReply::finished, this,
                [this, resReply, userId, masterToken, switchToken, owner, callback]() {
            resReply->deleteLater();

            QJsonObject tokenMap;
            if (resReply->error() == QNetworkReply::NoError) {
                for (const auto &rv : QJsonDocument::fromJson(resReply->readAll()).array()) {
                    QJsonObject r = rv.toObject();
                    if (!r["provides"].toString().contains("server")) continue;
                    QString mid = r["clientIdentifier"].toString();
                    QString at  = r["accessToken"].toString();
                    if (!mid.isEmpty() && !at.isEmpty()) tokenMap[mid] = at;
                }
            }

            QJsonObject a = loadAuth();
            a["active_user_id"]    = userId;
            a["active_user_token"] = masterToken; // always master JWT for plex.tv API

            if (owner) {
                // Swap JWT-bearing entries for the legacy switch token so PMS accepts them
                if (!switchToken.isEmpty() && switchToken != masterToken) {
                    for (auto it = tokenMap.begin(); it != tokenMap.end(); ++it) {
                        if (it.value().toString().startsWith(QLatin1String("eyJ")))
                            tokenMap[it.key()] = switchToken;
                    }
                }
            }

            // Never persist a JWT as a server token.  plex.tv hands back the account
            // JWT as the accessToken for owned servers, and PMS rejects those, so a
            // JWT that survived the swap above is not a credential — storing it only
            // buys an unexplained 401 later.  Shared servers (owned=false) come with
            // real opaque tokens straight from /api/v2/resources and are unaffected.
            int dropped = 0;
            for (const QString &mid : tokenMap.keys()) {
                if (tokenMap[mid].toString().startsWith(QLatin1String("eyJ"))) {
                    tokenMap.remove(mid);
                    dropped++;
                }
            }
            qWarning().noquote() << "[PlexAuth] server tokens usable=" << tokenMap.size()
                                 << "dropped(JWT)=" << dropped;

            // Every token we were given is unusable — activating would leave the
            // module authenticated but unable to reach any server.  Say so now.
            // (An empty map with nothing dropped just means the resource fetch
            // failed; that path still falls through and keeps the previous tokens.)
            if (tokenMap.isEmpty() && dropped > 0) {
                emit errorOccurred("PLEX DID NOT ISSUE A SERVER TOKEN FOR THIS DEVICE");
                return;
            }

            if (owner) {
                if (!tokenMap.isEmpty())
                    a["user_server_tokens"] = tokenMap;
                a["managed_user_tokens"] = QJsonObject{}; // cleared on owner switch
            } else {
                // Managed user: store their tokens; leave owner's user_server_tokens intact
                if (!tokenMap.isEmpty())
                    a["managed_user_tokens"] = tokenMap;
                // else: preserve existing managed_user_tokens if fetch failed
            }

            // Build the accessible server list for this user
            QJsonArray allServers = a["servers"].toArray();
            QJsonObject effectiveManaged = a["managed_user_tokens"].toObject();
            QVariantList accessible;
            if (!owner && !effectiveManaged.isEmpty()) {
                for (const auto &sv : allServers) {
                    QJsonObject s = sv.toObject();
                    if (effectiveManaged.contains(s["machineId"].toString()))
                        accessible.append(s.toVariantMap());
                }
            } else {
                for (const auto &sv : allServers) accessible.append(sv.toObject().toVariantMap());
            }

            saveAuth(a);
            callback(accessible);
        });
    });
}

// ---------------------------------------------------------------------------
// Plex Pass (intro/credits skip gating)
// ---------------------------------------------------------------------------

bool PlexBackend::has_plex_pass() const {
    return loadAuth()["account_plex_pass"].toBool();
}

// ModuleSettings shows a requires_capability setting only when its name is in
// this list; skip_credits requires "plexpass".
void PlexBackend::emitCapabilities() {
    emit dynamicOptionsReady("_capabilities",
        has_plex_pass() ? QVariantList{QStringLiteral("plexpass")} : QVariantList{});
}

// Asks plex.tv whether the signed-in account has Plex Pass. Always the master
// token: the question is about the account (see has_plex_pass), and it is the
// one plex.tv credential that is always on hand — a profile's switch token is
// never stored, and the owner's is a PMS-only legacy token plex.tv rejects.
void PlexBackend::fetchPlexPass() {
    const QString token = accountToken();
    if (token.isEmpty() || m_plexPassFetchInFlight) return;
    m_plexPassFetchInFlight = true;

    auto *reply = plexGet(QUrl(PLEX_TV + "/api/v2/user"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        m_plexPassFetchInFlight = false;
        if (reply->error() != QNetworkReply::NoError) {
            // Keep the cached answer, and leave m_plexPassRefreshed unset so the
            // next Settings visit tries again. A transient failure must not hide
            // settings from an account that has the Pass.
            qWarning().noquote() << "[Plex] Plex Pass check failed — status="
                                 << reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt()
                                 << reply->errorString();
            return;
        }
        m_plexPassRefreshed = true;

        // subscription.active is the direct answer; the "plexpass" role is the
        // same fact in the form plex.tv uses for permissions, and covers a
        // response that omits the subscription block.
        QJsonObject user = QJsonDocument::fromJson(reply->readAll()).object();
        bool pass = user["subscription"].toObject()["active"].toBool()
                 || user["roles"].toArray().contains(QJsonValue("plexpass"));

        QJsonObject a = loadAuth();
        // A response from an account that has since signed out must not
        // recreate the auth file logout just deleted.
        if (a["auth_token"].toString().isEmpty()) return;
        bool changed = !a.contains("account_plex_pass")
                    || a["account_plex_pass"].toBool() != pass;
        a["account_plex_pass"] = pass;
        saveAuth(a);

        // Only re-emit on a change: getUsers already reported the cached value,
        // and every emit makes Settings rebuild its list.
        if (changed) emitCapabilities();
    });
}

QString PlexBackend::accountToken() const {
    return loadAuth()["auth_token"].toString();
}

QString PlexBackend::userToken() const {
    QJsonObject auth = loadAuth();
    QString t = auth["active_user_token"].toString();
    return t.isEmpty() ? auth["auth_token"].toString() : t;
}

QString PlexBackend::videoQuality() const {
    QJsonObject cfg = loadConfig();
    return cfg["modules"].toObject()["com.240mp.plex"].toObject()["video_quality"].toString("auto");
}

// ---------------------------------------------------------------------------
// Item formatting
// ---------------------------------------------------------------------------

QString PlexBackend::msToDisplay(int ms) {
    if (ms <= 0) return QStringLiteral("0MIN");
    int totalMin = ms / 60000;
    int hours = totalMin / 60;
    int mins  = totalMin % 60;
    if (hours > 0)
        return QStringLiteral("%1HR:%2MIN").arg(hours).arg(mins, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1MIN").arg(mins);
}

static QStringList plexTags(const QJsonObject &m, const char *key) {
    QStringList out;
    for (const QJsonValue &v : m[QLatin1String(key)].toArray()) {
        const QString tag = v.toObject()["tag"].toString();
        if (!tag.isEmpty()) out << tag;
    }
    return out;
}

QVariantMap PlexBackend::formatItem(const QJsonObject &m) const {
    return QVariantMap{
        {"ratingKey",              m["ratingKey"].toString()},
        {"guid",                   m["guid"].toString()},
        {"title",                  m["title"].toString().toUpper()},
        {"titleSort",              m["titleSort"].toString().toUpper()},
        {"editionTitle",           m["editionTitle"].toString()},
        {"year",                   m["year"].toVariant()},
        {"duration",               m["duration"].toInt()},
        {"viewOffset",             m["viewOffset"].toInt()},
        {"viewCount",              m["viewCount"].toInt()},
        {"summary",                m["summary"].toString()},
        {"type",                   m["type"].toString("movie")},
        {"durationDisplay",        msToDisplay(m["duration"].toInt())},
        {"grandparentTitle",       m["grandparentTitle"].toString()},
        {"parentTitle",            m["parentTitle"].toString()},
        {"parentRatingKey",        m["parentRatingKey"].toString()},
        // The show's year on a season row, and the show's key on an episode row.
        // Neither is derivable from the item itself: an episode's own "year" is
        // its air year, not the show's, and Plex never sends a grandparentYear.
        {"parentYear",             m["parentYear"].toVariant()},
        {"grandparentRatingKey",   m["grandparentRatingKey"].toString()},
        {"index",                  m["index"].toInt()},
        {"parentIndex",            m["parentIndex"].toInt()},
        {"leafCount",              m["leafCount"].toInt()},
        {"viewedLeafCount",        m["viewedLeafCount"].toInt()},
        {"originallyAvailableAt",  m["originallyAvailableAt"].toString()},
        {"genres",                 plexTags(m, "Genre")},
        {"collections",            plexTags(m, "Collection")},
        {"thumb",                  m["thumb"].toString()},
        {"parentThumb",            m["parentThumb"].toString()},
        {"grandparentThumb",       m["grandparentThumb"].toString()},
    };
}

QString PlexBackend::image_url(const QString &thumb, int width, int height) const {
    const QString path = thumb.trimmed();
    if (path.isEmpty()) return {};
    const QString uri   = serverUrl();
    const QString token = serverToken();
    if (uri.isEmpty() || token.isEmpty()) return {};

    QUrlQuery q;
    q.addQueryItem("width",  QString::number(qBound(16, width,  1920)));
    q.addQueryItem("height", QString::number(qBound(16, height, 1080)));
    q.addQueryItem("minSize", QStringLiteral("1"));
    q.addQueryItem("upscale", QStringLiteral("1"));
    q.addQueryItem("url", path);
    q.addQueryItem("X-Plex-Token", token);
    return uri + QStringLiteral("/photo/:/transcode?") + q.query(QUrl::FullyEncoded);
}

void PlexBackend::flattenSeasons(const QVariantList &rawItems,
                                  std::function<void(const QVariantList &)> callback) {
    int seasonCount = 0;
    for (const auto &v : rawItems) {
        if (v.toMap()["type"].toString() == "season") seasonCount++;
    }
    if (seasonCount == 0) { callback(rawItems); return; }

    // One slot per raw item; non-seasons fill their slot immediately,
    // seasons fill theirs once their children arrive.
    auto *itemSlots = new QList<QVariantList>(rawItems.size());
    auto *pending   = new int(seasonCount);

    for (int i = 0; i < rawItems.size(); i++) {
        QVariantMap item = rawItems[i].toMap();
        if (item["type"].toString() == "season") {
            int idx = i;
            QString key = item["ratingKey"].toString();
            auto *reply = plexGet(
                QUrl(serverUrl() + "/library/metadata/" + key + "/children"), serverToken());
            connect(reply, &QNetworkReply::finished, this,
                    [this, reply, itemSlots, pending, idx, callback]() {
                reply->deleteLater();
                QVariantList eps;
                if (reply->error() == QNetworkReply::NoError) {
                    QJsonArray meta = QJsonDocument::fromJson(reply->readAll())
                                     .object()["MediaContainer"].toObject()["Metadata"].toArray();
                    for (const auto &mv : meta) eps.append(formatItem(mv.toObject()));
                }
                (*itemSlots)[idx] = eps;
                if (--(*pending) == 0) {
                    QVariantList result;
                    for (const auto &bucket : *itemSlots) result.append(bucket);
                    callback(result);
                    delete itemSlots;
                    delete pending;
                }
            });
        } else {
            (*itemSlots)[i] = {rawItems[i]};
        }
    }
}

// ---------------------------------------------------------------------------
// Sync Q_INVOKABLE slots
// ---------------------------------------------------------------------------

void PlexBackend::reset_device_check() {
    m_deviceVerified = false;
}

QString PlexBackend::get_auth_state() {
    QJsonObject auth = loadAuth();
    if (auth["auth_token"].toString().isEmpty()) return QStringLiteral("none");
    if (auth["active_server_uri"].toString().isEmpty()) return QStringLiteral("needs_user");
    return QStringLiteral("authed");
}

QString PlexBackend::get_active_user_name() {
    QJsonObject auth = loadAuth();
    QString uid = auth["active_user_id"].toString();
    for (const auto &v : auth["users"].toArray()) {
        QJsonObject u = v.toObject();
        if (u["id"].toString() == uid)
            return u["title"].toString();
    }
    return {};
}

QString PlexBackend::get_active_server_name() {
    QJsonObject auth = loadAuth();
    QString mid = auth["active_server_machine_id"].toString();
    for (const auto &v : auth["servers"].toArray()) {
        QJsonObject s = v.toObject();
        if (s["machineId"].toString() == mid)
            return s["name"].toString();
    }
    return {};
}

// Servers the active user can switch to, in {name, machineId} form for
// ServerSelect.qml. Mirrors getServers() filtering (managed users only see their
// own servers) but returns synchronously from cached auth so the main menu can
// offer an in-place server switch without a round-trip.
QVariantList PlexBackend::get_switchable_servers() {
    QJsonObject auth = loadAuth();
    QJsonObject managed = auth["managed_user_tokens"].toObject();
    bool managedActive = !managed.isEmpty();
    QVariantList list;
    for (const auto &v : auth["servers"].toArray()) {
        QJsonObject s = v.toObject();
        QString mid = s["machineId"].toString();
        if (managedActive && !managed.contains(mid)) continue;
        list.append(QVariantMap{{"name", s["name"].toString()}, {"machineId", mid}});
    }
    return list;
}

// A playback URL is worth logging -- it is the only way to tell afterwards
// whether a title direct-played or was transcoded -- but it can carry a token,
// so the token never reaches the journal.
static QString loggableUrl(QString u) {
    const int i = u.indexOf(QLatin1String("X-Plex-Token="));
    if (i < 0) return u;
    const int j = u.indexOf(QLatin1Char('&'), i);
    return u.left(i + 13) + QStringLiteral("<redacted>") + (j < 0 ? QString() : u.mid(j));
}

void PlexBackend::build_stream_url(const QString &ratingKey,
                                   const QString &partKey,
                                   const QString &sessionId) {
    QString uri = serverUrl();
    QString token = serverToken();
    // Cloud-hosted extras have part keys that already carry a query string
    // (e.g. /services/iva/assets/…/video.mp4?fmt=4&bitrate=750), so join with
    // '&' in that case — a second '?' makes PMS reject the request with a 400.
    QString url = uri + partKey
                + (partKey.contains('?') ? "&" : "?")
                + "X-Plex-Client-Identifier="   + clientId()
                + "&X-Plex-Session-Identifier=" + sessionId;
    qInfo("[Plex] playback DIRECT for %s -> %s",
          qPrintable(ratingKey), qPrintable(loggableUrl(url)));
    emit streamUrlReady(url, token);
}

// ---------------------------------------------------------------------------
// PIN auth
// ---------------------------------------------------------------------------

void PlexBackend::start_pin_auth() {
    // Generate a fresh ED25519 key pair for this registration
    QString kid = QUuid::createUuid().toString(QUuid::WithoutBraces);
    QByteArray body = generateAndSaveKeyPair(kid);

    // Persist the key ID so pollPinTick can find it
    QJsonObject auth = loadAuth();
    auth["jwt_key_id"] = kid;
    saveAuth(auth);

    QUrl url(PLEX_TV + "/api/v2/pins");
    auto *reply = plexPostJson(url, {}, body);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit errorOccurred("PIN REQUEST FAILED: " + reply->errorString());
            return;
        }
        QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object();
        m_pendingPinId = QString::number(data["id"].toInt());
        QString code   = data["code"].toString();
        emit pinReady(code, m_pendingPinId);
        m_pollTimer->start();
    });
}

void PlexBackend::pollPinTick() {
    if (m_pendingPinId.isEmpty()) { m_pollTimer->stop(); return; }

    QJsonObject auth = loadAuth();
    QString kid = auth["jwt_key_id"].toString();
    EVP_PKEY *pkey = loadPrivateKey();

    QUrl url(PLEX_TV + "/api/v2/pins/" + m_pendingPinId);
    if (pkey && !kid.isEmpty()) {
        // JWT flow: sign a device JWT and include it as a query param
        QString deviceJwt = buildDeviceJwt(pkey, kid);
        EVP_PKEY_free(pkey);
        QUrlQuery q;
        q.addQueryItem("deviceJWT", deviceJwt);
        url.setQuery(q);
    } else {
        if (pkey) EVP_PKEY_free(pkey);
    }

    auto *reply = plexGet(url, {});
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) return; // silent — keep polling
        QJsonObject data = QJsonDocument::fromJson(reply->readAll()).object();
        QString token = data["authToken"].toString();
        if (token.isEmpty()) return;
        m_pollTimer->stop();
        m_pendingPinId.clear();
        QJsonObject a = loadAuth();
        a["auth_token"] = token;
        qint64 exp = jwtExpClaim(token);
        if (exp > 0) a["jwt_exp"] = exp;
        QString uid = jwtUserIdClaim(token);
        if (!uid.isEmpty()) a["account_user_id"] = uid;
        saveAuth(a);
        fetchUsersAndServers(token);
    });
}

// ---------------------------------------------------------------------------
// fetchUsersAndServers — called after PIN auth succeeds
// ---------------------------------------------------------------------------

void PlexBackend::fetchUsersAndServers(const QString &token) {
    // Step 1: fetch home users
    QUrl usersUrl(PLEX_TV + "/api/v2/home/users");
    auto *usersReply = plexGet(usersUrl, token);
    connect(usersReply, &QNetworkReply::finished, this, [this, token, usersReply]() {
        usersReply->deleteLater();
        if (usersReply->error() != QNetworkReply::NoError) {
            emit errorOccurred("FAILED TO LOAD ACCOUNT: " + usersReply->errorString());
            return;
        }
        QJsonObject usersData = QJsonDocument::fromJson(usersReply->readAll()).object();
        QJsonArray rawUsers = usersData["users"].toArray();
        QJsonArray users;
        for (const auto &v : rawUsers)
            users.append(homeUserEntry(v.toObject()));

        // Step 2: fetch resources (servers)
        QUrl resUrl(PLEX_TV + "/api/v2/resources");
        QUrlQuery q;
        q.addQueryItem("includeHttps", "1");
        q.addQueryItem("includeRelay", "1");
        q.addQueryItem("includeIPv6", "1");
        resUrl.setQuery(q);
        auto *resReply = plexGet(resUrl, token);
        connect(resReply, &QNetworkReply::finished, this, [this, users, resReply, token]() {
            resReply->deleteLater();
            if (resReply->error() != QNetworkReply::NoError) {
                // Still emit users even if resource fetch fails
                QVariantList ul;
                for (const auto &v : users) ul.append(v.toObject().toVariantMap());
                emit usersLoaded(ul);
                return;
            }
            QJsonArray resources = QJsonDocument::fromJson(resReply->readAll()).array();

            // Collect all connections to probe
            struct ServerInfo {
                QString clientIdentifier;
                QString name;
                QJsonArray connections;
                QString accessToken;
            };
            QList<ServerInfo> pending;
            for (const auto &rv : resources) {
                QJsonObject res = rv.toObject();
                if (!res["provides"].toString().contains("server")) continue;
                pending.append({
                    res["clientIdentifier"].toString(),
                    res["name"].toString().toUpper(),
                    res["connections"].toArray(),
                    res["accessToken"].toString(token)
                });
            }

            // Probe servers sequentially, build list, then save + emit
            auto *serverList = new QJsonArray();
            auto *remaining  = new int(pending.size());

            if (pending.isEmpty()) {
                QJsonObject auth = loadAuth();
                auth["users"]   = users;
                auth["servers"] = QJsonArray{};
                saveAuth(auth);
                QVariantList ul;
                for (const auto &v : users) ul.append(v.toObject().toVariantMap());
                emit usersLoaded(ul);
                delete serverList;
                delete remaining;
                return;
            }

            // Collect per-server access tokens for all discovered servers so
            // serverToken() can use the right token for each server (critical
            // for shared/friend servers whose token differs from the account JWT).
            auto *allServerTokens = new QJsonObject();
            for (const auto &si : pending) {
                if (!si.accessToken.isEmpty())
                    (*allServerTokens)[si.clientIdentifier] = si.accessToken;
            }

            for (const auto &si : pending) {
                probeConnections(si.connections, [this, si, serverList, remaining, users, allServerTokens](QString uri) {
                    bool isLocal = !uri.isEmpty(); // probe only tries local; non-empty = LAN
                    bool isRelay = false;
                    if (uri.isEmpty()) {
                        // No local connection found. Prefer relay (Plex's own proxy,
                        // works for both API calls and file streaming from WAN).
                        for (const auto &cv : si.connections) {
                            QJsonObject c = cv.toObject();
                            if (c["relay"].toBool()) { uri = c["uri"].toString(); isRelay = true; break; }
                        }
                        // Owned servers often have no relay entry — fall back to a
                        // WAN IPv4 direct URL so the server still appears in the list.
                        // Skip IPv6-encoded plex.direct addresses (ULA range, local-only):
                        // IPv4 hostnames contain only digits+dashes; IPv6 contain hex letters.
                        if (uri.isEmpty()) {
                            for (const auto &cv : si.connections) {
                                QJsonObject c = cv.toObject();
                                if (c["relay"].toBool() || c["local"].toBool()) continue;
                                QString host = QUrl(c["uri"].toString()).host();
                                QString encoded = host.left(host.indexOf('.'));
                                bool isIpv6 = std::any_of(encoded.cbegin(), encoded.cend(),
                                                           [](QChar ch){ return ch.isLetter(); });
                                if (!isIpv6) { uri = c["uri"].toString(); break; }
                            }
                        }
                    }
                    if (!uri.isEmpty()) {
                        QJsonObject s;
                        s["machineId"] = si.clientIdentifier;
                        s["name"]      = si.name;
                        s["uri"]       = uri;
                        s["local"]     = isLocal;
                        s["relay"]     = isRelay;
                        serverList->append(s);
                    }
                    (*remaining)--;
                    if (*remaining == 0) {
                        QJsonObject auth = loadAuth();
                        auth["users"]   = users;
                        auth["servers"] = *serverList;
                        if (!allServerTokens->isEmpty())
                            auth["user_server_tokens"] = *allServerTokens;
                        saveAuth(auth);
                        QVariantList ul;
                        for (const auto &v : users) ul.append(v.toObject().toVariantMap());
                        emit usersLoaded(ul);
                        delete serverList;
                        delete remaining;
                        delete allServerTokens;
                    }
                });
            }
        });
    });
}

// ---------------------------------------------------------------------------
// Connection probing
// ---------------------------------------------------------------------------

void PlexBackend::probeConnections(const QJsonArray &connections,
                                   std::function<void(QString)> callback) {
    // Priority: local → remote (WAN direct) → relay.
    // Relay is last because it adds relay-server latency and not all PMS instances
    // support relay-based direct play. Remote WAN direct is tried before relay so
    // servers with proper external connectivity (NEWMINIFLIX etc.) get their best URL.
    // If direct play fails at playback time, Player.qml retries with transcode.
    QList<QString> uris;
    QList<QString> remote, relay;
    for (const auto &cv : connections) {
        QJsonObject c = cv.toObject();
        QString uri = c["uri"].toString();
        if (uri.isEmpty()) continue;
        if (!c["relay"].toBool() && c["local"].toBool())
            uris.append(uri);
        else if (c["relay"].toBool())
            relay.append(uri);
        else
            remote.append(uri);
    }
    uris += remote;
    uris += relay;

    if (uris.isEmpty()) { callback({}); return; }
    probeNext(uris, 0, callback);
}

void PlexBackend::probeNext(const QList<QString> &uris, int index,
                            std::function<void(QString)> callback) {
    if (index >= uris.size()) { callback({}); return; }
    QString uri = uris[index];
    auto *reply = plexGet(QUrl(uri + "/"), {});

    // 3-second timeout per probe
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(3000);
    connect(timer, &QTimer::timeout, this, [reply, timer]() {
        timer->deleteLater();
        reply->abort();
    });
    timer->start();

    connect(reply, &QNetworkReply::finished, this,
            [this, reply, timer, uris, index, uri, callback]() {
        timer->stop();
        timer->deleteLater();
        reply->deleteLater();
        if (reply->error() == QNetworkReply::NoError ||
            reply->error() == QNetworkReply::AuthenticationRequiredError) {
            // Any HTTP response means the host is reachable
            callback(uri);
        } else if (reply->error() == QNetworkReply::OperationCanceledError) {
            // Timed out — try next
            probeNext(uris, index + 1, callback);
        } else {
            probeNext(uris, index + 1, callback);
        }
    });
}

// ---------------------------------------------------------------------------
// load_users_from_cache
// ---------------------------------------------------------------------------

void PlexBackend::load_users_from_cache() {
    QJsonObject auth = loadAuth();
    QVariantList users;
    for (const auto &v : auth["users"].toArray())
        users.append(v.toObject().toVariantMap());
    emit usersLoaded(users);
}

// ---------------------------------------------------------------------------
// select_user
// ---------------------------------------------------------------------------

void PlexBackend::select_user(const QString &userId, const QString &pin) {
    activateUser(userId, pin, [this, userId](const QVariantList &accessibleServers) {
        QJsonObject cfg = loadConfig();
        QJsonObject mods = cfg["modules"].toObject();
        QJsonObject plexCfg = mods["com.240mp.plex"].toObject();
        plexCfg["current_user_id"] = userId;
        mods["com.240mp.plex"] = plexCfg;
        cfg["modules"] = mods;
        saveConfig(cfg);
        emit serversLoaded(accessibleServers);
    });
}

// ---------------------------------------------------------------------------
// select_server
// ---------------------------------------------------------------------------

void PlexBackend::select_server(const QString &machineId) {
    QJsonObject auth = loadAuth();
    QJsonObject server;
    for (const auto &v : auth["servers"].toArray()) {
        QJsonObject s = v.toObject();
        if (s["machineId"].toString() == machineId) { server = s; break; }
    }
    if (server.isEmpty()) { emit errorOccurred("SERVER NOT FOUND"); return; }

    // ratingKeys are server-local, so a cached year would be attributed to
    // whatever unrelated show holds that key on the new server.
    m_showYears.clear();

    auth["active_server_uri"]        = server["uri"].toString();
    auth["active_server_machine_id"] = machineId;
    saveAuth(auth);

    QJsonObject cfg = loadConfig();
    QJsonObject mods = cfg["modules"].toObject();
    QJsonObject plexCfg = mods["com.240mp.plex"].toObject();
    plexCfg["server_machine_id"] = machineId;
    mods["com.240mp.plex"] = plexCfg;
    cfg["modules"] = mods;
    saveConfig(cfg);

    emit authSuccess();
}

// ---------------------------------------------------------------------------
// logout
// ---------------------------------------------------------------------------

void PlexBackend::logout() {
    QString token = accountToken();
    auto finish = [this]() {
        QFile::remove(m_dataRoot + "/plex_auth.json");
        QFile::remove(m_dataRoot + "/plex_key.pem");
        m_clientId.clear();
        m_deviceVerified = false;
        emit logoutComplete();
        emit authStateChanged();
    };
    if (token.isEmpty()) { finish(); return; }
    deleteDeviceThenAuth(token, finish);
}

void PlexBackend::deleteDeviceThenAuth(const QString &token, std::function<void()> finish) {
    // Fetch the device list to find our device's numeric Plex ID (not the UUID)
    auto *listReply = plexGet(QUrl(PLEX_TV + "/api/v2/devices"), token);
    connect(listReply, &QNetworkReply::finished, this,
            [this, listReply, token, finish]() {
        listReply->deleteLater();

        // No JWT-era self-deregistration endpoint exists yet in Plex's public API.
        // DELETE /api/v2/devices/{uuid} → 405, DELETE /api/v2/auth/jwk/{kid} → 404.
        // The legacy XML path returns 200 but only removes the legacy device record,
        // not the JWT registration visible in app.plex.tv. We fire it anyway as a
        // best-effort cleanup. The device is functionally dead after logout regardless:
        // plex_key.pem is deleted so it can never sign a refresh JWT.
        QString numericId;
        if (listReply->error() == QNetworkReply::NoError) {
            QJsonArray devices = QJsonDocument::fromJson(listReply->readAll()).array();
            QString ourId = clientId();
            for (const auto &dv : devices) {
                QJsonObject d = dv.toObject();
                if (d["clientIdentifier"].toString() == ourId) {
                    numericId = QString::number(d["id"].toInt());
                    break;
                }
            }
        }

        if (numericId.isEmpty()) { finish(); return; }

        auto *devReply = plexDelete(QUrl(PLEX_TV + "/devices/" + numericId + ".xml"), token);
        connect(devReply, &QNetworkReply::finished, this, [devReply, finish]() {
            devReply->deleteLater();
            finish();
        });
    });
}

// ---------------------------------------------------------------------------
// Browse
// ---------------------------------------------------------------------------

void PlexBackend::load_libraries() {
    checkAndRefreshOnStartup([this]() {
        load_libraries_impl();
    });
}

void PlexBackend::load_libraries_impl() {
    QString uri   = serverUrl();
    QString token = serverToken();
    if (uri.isEmpty()) { emit errorOccurred("NO SERVER CONFIGURED"); return; }

    // The one line that says whether we are about to hand PMS something it can
    // use.  "JWT" here means a 401 is coming; see tokenShape.
    qWarning().noquote() << "[PlexAuth] load_libraries mid="
                         << midTail(loadAuth()["active_server_machine_id"].toString())
                         << "token=" << tokenShape(token);

    // Check continue watching
    QUrl cwUrl(uri + "/hubs/continueWatching");
    QUrlQuery cwq; cwq.addQueryItem("limit","1");
    cwUrl.setQuery(cwq);
    auto *cwReply = plexGet(cwUrl, token);
    connect(cwReply, &QNetworkReply::finished, this, [this, cwReply, uri, token]() {
        cwReply->deleteLater();
        bool hasCw = false;
        if (cwReply->error() == QNetworkReply::NoError) {
            QJsonArray hubs = QJsonDocument::fromJson(cwReply->readAll())
                              .object()["MediaContainer"].toObject()["Hub"].toArray();
            hasCw = !hubs.isEmpty() && !hubs[0].toObject()["Metadata"].toArray().isEmpty();
        }

        auto *secReply = plexGet(QUrl(uri + "/library/sections"), token);
        connect(secReply, &QNetworkReply::finished, this, [this, secReply, hasCw]() {
            secReply->deleteLater();
            int secStatus = secReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (secReply->error() != QNetworkReply::NoError) {
                if (secStatus == 498) {
                    handle498([this]{ load_libraries_impl(); });
                } else if (secStatus == 401) {
                    // 401 from PMS means this server rejected our token — the plex.tv account
                    // auth is NOT invalidated. Do not delete plex_auth.json.
                    //
                    // The usual cause is a stale per-server token: the map is first written at
                    // link time straight from /api/v2/resources, where servers the user owns
                    // come back with a plex.tv JWT that PMS does not accept. activateUser swaps
                    // those for a PMS-usable token during user selection, but that swap is
                    // skipped silently if either of its two requests fails (a brief network
                    // blip during first-run setup is enough), leaving the JWT in place forever.
                    //
                    // So before surfacing an error, re-run activateUser for the active user to
                    // refetch and rewrite the token map, then retry once. m_serverAuthRetried
                    // keeps that to a single attempt.
                    // activateUser emits its own "USER NOT FOUND" if the id isn't in the
                    // cached users array, which would be a confusing thing to show here —
                    // so only take the retry path when we know it will resolve.
                    QJsonObject a = loadAuth();
                    QString uid = a["active_user_id"].toString();
                    bool known = false;
                    for (const auto &v : a["users"].toArray())
                        if (v.toObject()["id"].toString() == uid) { known = true; break; }
                    if (!m_serverAuthRetried && !uid.isEmpty() && known) {
                        m_serverAuthRetried = true;
                        qWarning("[PlexBackend] PMS rejected our token — refreshing server tokens and retrying");
                        // No PIN here: if the profile needs one, activateUser emits
                        // userPinRequired and the view prompts.
                        activateUser(uid, QString(),
                                     [this](const QVariantList &) { load_libraries_impl(); });
                    } else {
                        m_serverAuthRetried = false;
                        // A JWT-shaped token means plex.tv never issued a server
                        // credential for us — naming that is more use than "try again".
                        emit errorOccurred(
                            serverToken().startsWith(QLatin1String("eyJ"))
                                ? "PLEX DID NOT ISSUE A SERVER TOKEN FOR THIS DEVICE. "
                                  "SIGN OUT AND SIGN IN AGAIN."
                                : "SERVER REJECTED THIS DEVICE. PLEASE TRY AGAIN.");
                    }
                } else {
                    emit errorOccurred("LOAD LIBRARIES FAILED: " + secReply->errorString());
                }
                return;
            }
            m_serverAuthRetried = false; // this server accepted our token; re-arm the retry
            QJsonArray sections = QJsonDocument::fromJson(secReply->readAll())
                                  .object()["MediaContainer"].toObject()["Directory"].toArray();

            QJsonObject auth = loadAuth();
            QString machineId = auth["active_server_machine_id"].toString();
            QJsonObject libEnabled = loadConfig()["modules"].toObject()
                                     ["com.240mp.plex"].toObject()["libraries"].toObject();

            QVariantList items;
            if (hasCw)
                items.append(QVariantMap{{"key","continue_watching"},{"title","CONTINUE WATCHING"},
                                         {"sectionId",QVariant()},{"sectionType",QVariant()}});

            for (const auto &sv : sections) {
                QJsonObject s = sv.toObject();
                if (!kSupportedLibraryTypes.contains(s["type"].toString())) continue;
                QString key = s["key"].toString();
                QString libKey = machineId.isEmpty() ? key : machineId + "_" + key;
                if (!libEnabled.isEmpty() && !libEnabled[libKey].toBool(true)) continue;
                items.append(QVariantMap{
                    {"key",         key},
                    {"title",       s["title"].toString().toUpper()},
                    {"sectionId",   key},
                    {"sectionType", s["type"].toString()},
                });
            }

            // Probe for a live-TV DVR. When present, inject a synthetic "LIVE TV"
            // row right after CONTINUE WATCHING (mirrors that synthetic row). The
            // emit is deferred into this callback so the row's position is stable.
            QString uri = serverUrl(), token = serverToken();
            bool hadCw = hasCw;
            auto *dvrReply = plexGet(QUrl(uri + "/livetv/dvrs"), token);
            connect(dvrReply, &QNetworkReply::finished, this,
                    [this, dvrReply, items, hadCw]() mutable {
                dvrReply->deleteLater();
                bool hasLive = false;
                if (dvrReply->error() == QNetworkReply::NoError) {
                    QJsonArray dvrs = QJsonDocument::fromJson(dvrReply->readAll())
                                      .object()["MediaContainer"].toObject()["Dvr"].toArray();
                    for (const auto &dv : dvrs)
                        if (!dv.toObject()["lineup"].toString().isEmpty()) { hasLive = true; break; }
                }
                if (hasLive) {
                    items.insert(hadCw ? 1 : 0, QVariantMap{
                        {"key","live_tv"},{"title","LIVE TV"},
                        {"sectionId",QVariant()},{"sectionType",QVariant()}});
                }
                emit librariesLoaded(items);
            });
        });
    });
}

void PlexBackend::load_continue_watching() {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/hubs/continueWatching"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this]{ load_continue_watching(); }); return;
            }
            emit errorOccurred("CONTINUE WATCHING FAILED: " + reply->errorString()); return;
        }
        QJsonArray hubs = QJsonDocument::fromJson(reply->readAll())
                          .object()["MediaContainer"].toObject()["Hub"].toArray();
        QVariantList items;
        for (const auto &hv : hubs)
            for (const auto &mv : hv.toObject()["Metadata"].toArray())
                items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) { emit continueWatchingLoaded(flat); });
    });
}

void PlexBackend::load_section_hubs(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/hubs/sections/" + sectionId);
    QUrlQuery q; q.addQueryItem("count","20"); url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId]{ load_section_hubs(sectionId); }); return;
            }
            emit errorOccurred("LOAD HUBS FAILED: " + reply->errorString()); return;
        }
        QJsonArray hubs = QJsonDocument::fromJson(reply->readAll())
                          .object()["MediaContainer"].toObject()["Hub"].toArray();
        QVariantList result;
        for (const auto &hv : hubs) {
            QJsonObject h = hv.toObject();
            if (h["Metadata"].toArray().isEmpty() && h["size"].toInt() == 0) continue;
            result.append(QVariantMap{
                {"title",   h["title"].toString().toUpper()},
                {"key",     h["key"].toString()},
                {"hubKey",  h["hubKey"].toString()},
            });
        }
        emit hubsLoaded(result);
    });
}

void PlexBackend::load_items_for_hub(const QString &hubKey) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url = hubKey.startsWith("http") ? QUrl(hubKey) : QUrl(uri + hubKey);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, hubKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, hubKey]{ load_items_for_hub(hubKey); }); return;
            }
            emit errorOccurred("LOAD HUB ITEMS FAILED: " + reply->errorString()); return;
        }
        QJsonObject container = QJsonDocument::fromJson(reply->readAll()).object();
        QJsonObject mc = container["MediaContainer"].toObject();
        QJsonArray metadata = mc.isEmpty() ? container["Metadata"].toArray() : mc["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) { emit itemsLoaded(flat); });
    });
}

void PlexBackend::load_library_all(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/library/sections/" + sectionId + "/all");
    QUrlQuery q; q.addQueryItem("sort","titleSort"); url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId]{ load_library_all(sectionId); }); return;
            }
            emit errorOccurred("LOAD LIBRARY FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) { emit itemsLoaded(flat); });
    });
}

void PlexBackend::load_collections(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/sections/" + sectionId + "/collections"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId]{ load_collections(sectionId); }); return;
            }
            emit errorOccurred("LOAD COLLECTIONS FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) {
            QJsonObject m = mv.toObject();
            // childCount so a picker can say how much is in it before you pick.
            items.append(QVariantMap{{"ratingKey",m["ratingKey"].toString()},
                                     {"title",m["title"].toString().toUpper()},
                                     {"childCount",m["childCount"].toInt()},
                                     {"type","collection"}});
        }
        emit collectionsLoaded(items);
    });
}

void PlexBackend::load_collection_items(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/collections/" + ratingKey + "/items"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_collection_items(ratingKey); }); return;
            }
            emit errorOccurred("LOAD COLLECTION ITEMS FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) { emit itemsLoaded(flat); });
    });
}

void PlexBackend::load_playlists(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/playlists");
    QUrlQuery q; q.addQueryItem("sectionID",sectionId); q.addQueryItem("playlistType","video"); url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId]{ load_playlists(sectionId); }); return;
            }
            emit errorOccurred("LOAD PLAYLISTS FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) {
            QJsonObject m = mv.toObject();
            items.append(QVariantMap{{"ratingKey",m["ratingKey"].toString()},
                                     {"title",m["title"].toString().toUpper()},
                                     {"leafCount",m["leafCount"].toInt()},
                                     {"type","playlist"}});
        }
        emit playlistsLoaded(items);
    });
}

void PlexBackend::load_playlist_items(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/playlists/" + ratingKey + "/items"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_playlist_items(ratingKey); }); return;
            }
            emit errorOccurred("LOAD PLAYLIST ITEMS FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) { emit itemsLoaded(flat); });
    });
}

void PlexBackend::load_categories(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/sections/" + sectionId + "/filters"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId]{ load_categories(sectionId); }); return;
            }
            emit errorOccurred("LOAD CATEGORIES FAILED: " + reply->errorString()); return;
        }
        QJsonArray dirs = QJsonDocument::fromJson(reply->readAll())
                          .object()["MediaContainer"].toObject()["Directory"].toArray();
        QVariantList items;
        for (const auto &fv : dirs) {
            QJsonObject f = fv.toObject();
            items.append(QVariantMap{
                {"key",        f["filter"].toString()},
                {"title",      f["title"].toString().toUpper()},
                {"sectionId",  sectionId},
                {"filterType", f["filterType"].toString("string")},
            });
        }
        emit categoriesLoaded(items);
    });
}

void PlexBackend::load_category_items(const QString &sectionId, const QString &filterKey) {
    QString uri = serverUrl(), token = serverToken();
    if (filterKey.contains('=')) {
        // Filtered items: /library/sections/{id}/all?genre=50553
        QStringList parts = filterKey.split('=', Qt::KeepEmptyParts);
        QUrl url(uri + "/library/sections/" + sectionId + "/all");
        QUrlQuery q; q.addQueryItem(parts[0], parts[1]); q.addQueryItem("sort","titleSort"); url.setQuery(q);
        auto *reply = plexGet(url, token);
        connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId, filterKey]() {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                    handle498([this, sectionId, filterKey]{ load_category_items(sectionId, filterKey); }); return;
                }
                emit errorOccurred("LOAD CATEGORY ITEMS FAILED: " + reply->errorString()); return;
            }
            QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                                  .object()["MediaContainer"].toObject()["Metadata"].toArray();
            QVariantList items;
            for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
            flattenSeasons(items, [this](const QVariantList &flat) { emit itemsLoaded(flat); });
        });
    } else {
        // Filter values: /library/sections/{id}/genre
        auto *reply = plexGet(QUrl(uri + "/library/sections/" + sectionId + "/" + filterKey), token);
        connect(reply, &QNetworkReply::finished, this, [this, reply, filterKey, sectionId]() {
            reply->deleteLater();
            if (reply->error() != QNetworkReply::NoError) {
                if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                    handle498([this, sectionId, filterKey]{ load_category_items(sectionId, filterKey); }); return;
                }
                emit errorOccurred("LOAD CATEGORY ITEMS FAILED: " + reply->errorString()); return;
            }
            QJsonArray dirs = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Directory"].toArray();
            QVariantList items;
            for (const auto &dv : dirs) {
                QJsonObject d = dv.toObject();
                items.append(QVariantMap{
                    {"ratingKey", d["key"].toString()},
                    {"title",     d["title"].toString().toUpper()},
                    {"year",      QVariant()},
                    {"duration",  QVariant()},
                    {"viewOffset",0},
                    {"summary",   QString{}},
                    {"type",      "genre_item"},
                    {"_filterKey",filterKey},
                    {"_sectionId",sectionId},
                });
            }
            emit itemsLoaded(items);
        });
    }
}

// Folder browsing — Plex's "by folder" library view, which walks the library's
// on-disk directory tree instead of its metadata. A section's top level is
// /library/sections/{id}/folder; every level below it is reached by following the
// key the server put on the folder row (…/folder?parent=<n>), passed back here
// verbatim rather than rebuilt, so the parent ids stay the server's business.
//
// The response mixes two shapes: folder rows arrive under Directory on some PMS
// versions and under Metadata (type "folder") on others, while leaf media always
// arrives under Metadata. Both arrays are read, and a Metadata entry only counts
// as media when it carries a ratingKey.
void PlexBackend::load_folder(const QString &sectionId, const QString &folderKey) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + (folderKey.isEmpty() ? "/library/sections/" + sectionId + "/folder"
                                        : folderKey));
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sectionId, folderKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, sectionId, folderKey]{ load_folder(sectionId, folderKey); }); return;
            }
            emit errorOccurred("LOAD FOLDERS FAILED: " + reply->errorString()); return;
        }
        QJsonObject mc = QJsonDocument::fromJson(reply->readAll())
                         .object()["MediaContainer"].toObject();
        QVariantList items;
        // A folder row with no key is not openable, so it is dropped rather than
        // listed as a dead end.
        auto appendFolder = [&items, &sectionId](const QJsonObject &d) {
            QString key = d["key"].toString();
            if (key.isEmpty()) return;
            items.append(QVariantMap{
                {"title",     d["title"].toString().toUpper()},
                {"type",      "folder"},
                {"folderKey", key},
                {"sectionId", sectionId},
            });
        };
        for (const auto &dv : mc["Directory"].toArray()) appendFolder(dv.toObject());
        for (const auto &mv : mc["Metadata"].toArray()) {
            QJsonObject m = mv.toObject();
            if (m["ratingKey"].toString().isEmpty() || m["type"].toString() == "folder")
                appendFolder(m);
            else
                items.append(formatItem(m));
        }
        emit folderLoaded(items);
    });
}

void PlexBackend::check_section_capabilities(const QString &sectionId) {
    QString uri = serverUrl(), token = serverToken();

    auto *caps = new QVariantMap{{"recommended",false},{"collections",false},{"playlists",false}};
    auto *remaining = new int(3);
    auto done = [this, caps, remaining]() {
        (*remaining)--;
        if (*remaining == 0) {
            emit capabilitiesLoaded(*caps);
            delete caps;
            delete remaining;
        }
    };

    // Hubs
    QUrl hubsUrl(uri + "/hubs/sections/" + sectionId);
    QUrlQuery hq; hq.addQueryItem("count","1"); hubsUrl.setQuery(hq);
    auto *hubReply = plexGet(hubsUrl, token);
    connect(hubReply, &QNetworkReply::finished, this, [this, hubReply, caps, done, sectionId]() {
        hubReply->deleteLater();
        if (hubReply->error() == QNetworkReply::NoError) {
            QJsonArray hubs = QJsonDocument::fromJson(hubReply->readAll())
                              .object()["MediaContainer"].toObject()["Hub"].toArray();
            (*caps)["recommended"] = !hubs.isEmpty();
        } else if (hubReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
            handle498([this, sectionId]{ check_section_capabilities(sectionId); });
        }
        done();
    });

    // Collections
    QUrl collUrl(uri + "/library/sections/" + sectionId + "/collections");
    QUrlQuery cq; cq.addQueryItem("X-Plex-Container-Size","0"); collUrl.setQuery(cq);
    auto *collReply = plexGet(collUrl, token);
    connect(collReply, &QNetworkReply::finished, this, [this, collReply, caps, done, sectionId]() {
        collReply->deleteLater();
        if (collReply->error() == QNetworkReply::NoError) {
            int total = QJsonDocument::fromJson(collReply->readAll())
                        .object()["MediaContainer"].toObject()["totalSize"].toInt();
            (*caps)["collections"] = total > 0;
        } else if (collReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
            handle498([this, sectionId]{ check_section_capabilities(sectionId); });
        }
        done();
    });

    // Playlists
    QUrl plUrl(uri + "/playlists");
    QUrlQuery pq; pq.addQueryItem("sectionID",sectionId); pq.addQueryItem("playlistType","video");
    pq.addQueryItem("X-Plex-Container-Size","0"); plUrl.setQuery(pq);
    auto *plReply = plexGet(plUrl, token);
    connect(plReply, &QNetworkReply::finished, this, [this, plReply, caps, done, sectionId]() {
        plReply->deleteLater();
        if (plReply->error() == QNetworkReply::NoError) {
            int total = QJsonDocument::fromJson(plReply->readAll())
                        .object()["MediaContainer"].toObject()["totalSize"].toInt();
            (*caps)["playlists"] = total > 0;
        } else if (plReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
            handle498([this, sectionId]{ check_section_capabilities(sectionId); });
        }
        done();
    });
}

// ---------------------------------------------------------------------------
// Item detail & playback
// ---------------------------------------------------------------------------

QString PlexBackend::mediaFilePath(const QJsonObject &meta) {
    QJsonArray mediaArr = meta["Media"].toArray();
    if (mediaArr.isEmpty()) return {};
    QJsonArray partArr = mediaArr.first().toObject()["Part"].toArray();
    if (partArr.isEmpty()) return {};
    return partArr.first().toObject()["file"].toString();
}

// /library/metadata/{key} for a fetch whose result is handed to the Player.
// includeMarkers makes PMS attach the intro/credits markers buildItemDetail
// reads; they are only returned when asked for. Browse-only fetches (extras,
// show year) don't need them and keep using the bare URL.
static QUrl playableMetadataUrl(const QString &serverUri, const QString &ratingKey) {
    QUrl url(serverUri + "/library/metadata/" + ratingKey);
    url.setQuery(QUrlQuery{{"includeMarkers", "1"}});
    return url;
}

QVariantMap PlexBackend::buildItemDetail(const QJsonObject &meta) const {
    const QString uri = serverUrl();
    // Guard against metadata with no media/part (e.g. an item the server can't
    // play). Return an empty map so callers fall back to their no-detail path
    // instead of emitting a detail with empty stream/part keys.
    QJsonArray mediaArr = meta["Media"].toArray();
    if (mediaArr.isEmpty()) return {};
    QJsonObject media = mediaArr.first().toObject();
    QJsonArray partArr = media["Part"].toArray();
    if (partArr.isEmpty()) return {};
    QJsonObject part  = partArr.first().toObject();
    QJsonArray streams = part["Stream"].toArray();

    static const QSet<QString> IMAGE_SUB_CODECS = {
        "pgssub","dvdsub","dvbsub","hdmv_pgs_subtitle","dvd_subtitle"
    };

    QVariantList audioStreams;
    QVariantList subtitleStreams;
    // The "OFF" pseudo-stream uses an empty language so subtitles-off carry-over
    // is matched by the Player via its explicit "__off__" sentinel, not by language.
    subtitleStreams.append(QVariantMap{{"id","0"},{"displayTitle","OFF"},
                                       {"language",""},
                                       {"selected",false},{"imageSubtitle",false}});
    QString selectedAudio, selectedSubtitle = "0";
    QString videoCodec;

    for (const auto &sv : streams) {
        QJsonObject s = sv.toObject();
        int st  = s["streamType"].toInt();
        QString sid   = QString::number(s["id"].toInt());
        QString title = s["displayTitle"].toString(s["language"].toString("UNKNOWN")).toUpper();
        // Prefer the ISO language code (stable across episodes); fall back to the
        // human-readable language name. Used for audio/subtitle carry-over matching.
        QString lang  = s["languageCode"].toString(s["language"].toString()).toLower();
        QString codec = s["codec"].toString().toLower();
        if (st == 1) {
            videoCodec = codec;
        } else if (st == 2) {
            audioStreams.append(QVariantMap{{"id",sid},{"displayTitle",title},{"language",lang}});
            if (s["selected"].toBool() && selectedAudio.isEmpty())
                selectedAudio = sid;
        } else if (st == 3) {
            bool isImage = IMAGE_SUB_CODECS.contains(codec);
            QString subKey = s["key"].toString();
            QString subUrl = subKey.isEmpty() ? "" : uri + subKey;
            subtitleStreams.append(QVariantMap{{"id",sid},{"displayTitle",title},{"language",lang},{"imageSubtitle",isImage},{"subUrl",subUrl},{"forced",s["forced"].toBool()}});
            if (s["selected"].toBool() && selectedSubtitle == "0")
                selectedSubtitle = sid;
        }
    }
    if (selectedAudio.isEmpty() && !audioStreams.isEmpty())
        selectedAudio = audioStreams[0].toMap()["id"].toString();

    bool forceTranscode = (videoQuality() != "auto");
    qDebug() << "[Plex] Item detail loaded — codec:" << videoCodec
             << "| quality:" << videoQuality()
             << "| playback:" << (forceTranscode ? "transcode" : "direct play");
    int duration = meta["duration"].toInt();

    // Intro/credits markers for the Player's skip support (present only when the
    // fetch asked for includeMarkers). Offsets are in file time, which matches
    // mpv's position on both paths because a transcode is always requested from
    // offset 0. Other marker types (commercial) are not skippable here.
    QVariantList markers;
    for (const auto &mv : meta["Marker"].toArray()) {
        QJsonObject mk = mv.toObject();
        QString mtype = mk["type"].toString();
        if (mtype != "intro" && mtype != "credits") continue;
        markers.append(QVariantMap{
            {"type",    mtype},
            {"startMs", mk["startTimeOffset"].toInt()},
            {"endMs",   mk["endTimeOffset"].toInt()},
        });
    }

    return QVariantMap{
        {"ratingKey",        meta["ratingKey"].toString()},
        {"guid",             meta["guid"].toString()},
        {"title",            meta["title"].toString().toUpper()},
        {"editionTitle",     meta["editionTitle"].toString()},
        {"year",             meta["year"].toVariant()},
        {"duration",         duration},
        {"viewOffset",       meta["viewOffset"].toInt()},
        {"summary",          meta["summary"].toString()},
        {"partKey",          part["key"].toString()},
        {"partId",           QString::number(part["id"].toInt())},
        {"audioStreams",     audioStreams},
        {"subtitleStreams",  subtitleStreams},
        {"selectedAudioId",  selectedAudio},
        {"selectedSubtitleId", selectedSubtitle},
        {"durationDisplay",  msToDisplay(duration)},
        {"forceTranscode",   forceTranscode},
        {"type",             meta["type"].toString()},
        {"index",            meta["index"].toInt()},
        {"parentIndex",      meta["parentIndex"].toInt()},
        {"parentRatingKey",  meta["parentRatingKey"].toString()},
        {"grandparentTitle", meta["grandparentTitle"].toString()},
        {"parentTitle",      meta["parentTitle"].toString()},
        {"parentYear",       meta["parentYear"].toVariant()},
        {"grandparentRatingKey", meta["grandparentRatingKey"].toString()},
        {"markers",          markers},
    };
}

void PlexBackend::load_show_year(const QString &showRatingKey) {
    if (showRatingKey.isEmpty()) return;
    const auto cached = m_showYears.constFind(showRatingKey);
    if (cached != m_showYears.constEnd()) {
        emit showYearReady(showRatingKey, *cached);
        return;
    }

    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/metadata/" + showRatingKey), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, showRatingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, showRatingKey]{ load_show_year(showRatingKey); }); return;
            }
            // Only a card's filename depends on this, so a failure is silent —
            // the caller falls back to a name without the year.
            return;
        }
        QJsonArray metaArr = QJsonDocument::fromJson(reply->readAll())
                             .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (metaArr.isEmpty()) return;
        const int year = metaArr[0].toObject()["year"].toInt();
        m_showYears.insert(showRatingKey, year);
        emit showYearReady(showRatingKey, year);
    });
}

void PlexBackend::load_item_detail(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(playableMetadataUrl(uri, ratingKey), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_item_detail(ratingKey); }); return;
            }
            emit errorOccurred("LOAD DETAIL FAILED: " + reply->errorString()); return;
        }
        QJsonArray metaArr = QJsonDocument::fromJson(reply->readAll())
                             .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (metaArr.isEmpty()) { emit errorOccurred("LOAD DETAIL FAILED: empty metadata"); return; }
        emit itemLoaded(buildItemDetail(metaArr[0].toObject()));
    });
}

void PlexBackend::load_children(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/metadata/" + ratingKey + "/children"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_children(ratingKey); }); return;
            }
            emit errorOccurred("LOAD CHILDREN FAILED: " + reply->errorString()); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        emit childrenLoaded(items);
    });
}

void PlexBackend::load_extras(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/metadata/" + ratingKey + "/extras"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_extras(ratingKey); }); return;
            }
            // No errorOccurred here: the detail views' error handlers reset
            // loading/play state, and a failed extras fetch must not do that.
            qDebug() << "[Plex] Load extras failed:" << reply->errorString();
            emit extrasLoaded(QVariantList{}); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        QVariantList items;
        for (const auto &mv : metadata) {
            QJsonObject meta = mv.toObject();
            QVariantMap detail = buildItemDetail(meta);
            if (detail.isEmpty()) continue; // metadata-only extra, nothing playable

            // "behindTheScenes" → "BEHIND THE SCENES". Plex's own UI shortens
            // the raw "sceneOrSample" subtype to just "Scene"; match that.
            QString subtype = meta["subtype"].toString();
            QString label;
            if (subtype == "sceneOrSample") {
                label = QStringLiteral("SCENE");
            } else {
                for (const QChar &c : subtype) {
                    if (c.isUpper() && !label.isEmpty()) label += ' ';
                    label += c.toUpper();
                }
            }
            detail["extraTypeLabel"] = label.isEmpty() ? QStringLiteral("EXTRA") : label;
            items.append(detail);
        }
        emit extrasLoaded(items);
    });
}

void PlexBackend::load_on_deck_for(const QString &ratingKey) {
    QString uri = serverUrl(), token = serverToken();
    auto *reply = plexGet(QUrl(uri + "/library/metadata/" + ratingKey + "/onDeck"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ratingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey]{ load_on_deck_for(ratingKey); }); return;
            }
            emit inProgressEpisodeLoaded(QVariantMap{}); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        for (const auto &mv : metadata) {
            QJsonObject m = mv.toObject();
            if (m["viewOffset"].toInt() > 0) {
                emit inProgressEpisodeLoaded(formatItem(m));
                return;
            }
        }
        emit inProgressEpisodeLoaded(QVariantMap{});
    });
}

void PlexBackend::load_next_episode(const QString &currentRatingKey) {
    QString uri = serverUrl(), token = serverToken();
    // Step 1: fetch the current episode's metadata to learn its season
    // (parentRatingKey) and episode number (index).
    auto *reply = plexGet(QUrl(uri + "/library/metadata/" + currentRatingKey), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, currentRatingKey, uri, token]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, currentRatingKey]{ load_next_episode(currentRatingKey); }); return;
            }
            emit nextEpisodeReady(QVariantMap{}); return;
        }
        QJsonArray metaArr = QJsonDocument::fromJson(reply->readAll())
                             .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (metaArr.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }
        QJsonObject meta = metaArr[0].toObject();

        const QString seasonKey   = meta["parentRatingKey"].toString();
        const int     currentIndex = meta["index"].toInt();
        // Server-side file of the episode that just finished. Stacked shows back
        // several episode entries with ONE physical file (e.g. an "E01-E02" file);
        // advancing into such a sibling would just replay the same file, so we
        // skip every sibling sharing this path and land on the next distinct file.
        const QString currentFile = mediaFilePath(meta);
        if (meta["type"].toString() != "episode" || seasonKey.isEmpty()) {
            emit nextEpisodeReady(QVariantMap{}); return;
        }

        // Step 2: fetch the season's episodes and pick the one whose index is the
        // smallest value strictly greater than the current episode (robust to gaps
        // and arbitrary ordering), skipping siblings backed by the same file.
        auto *childReply = plexGet(QUrl(uri + "/library/metadata/" + seasonKey + "/children"), token);
        connect(childReply, &QNetworkReply::finished, this,
                [this, childReply, currentRatingKey, currentIndex, currentFile, uri, token]() {
            childReply->deleteLater();
            if (childReply->error() != QNetworkReply::NoError) {
                if (childReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                    handle498([this, currentRatingKey]{ load_next_episode(currentRatingKey); }); return;
                }
                emit nextEpisodeReady(QVariantMap{}); return;
            }
            QJsonArray eps = QJsonDocument::fromJson(childReply->readAll())
                             .object()["MediaContainer"].toObject()["Metadata"].toArray();
            QString nextKey;
            int nextIndex = 0;
            for (const auto &ev : eps) {
                QJsonObject e = ev.toObject();
                int idx = e["index"].toInt();
                const QString file = mediaFilePath(e);
                // Skip siblings that share the just-played file (stacked entries).
                const bool sameFile = (!currentFile.isEmpty() && file == currentFile);
                if (idx > currentIndex && !sameFile && (nextKey.isEmpty() || idx < nextIndex)) {
                    nextIndex = idx;
                    nextKey   = e["ratingKey"].toString();
                }
            }
            if (nextKey.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }

            // Step 3: fetch the next episode's full metadata and build playable detail.
            auto *detailReply = plexGet(playableMetadataUrl(uri, nextKey), token);
            connect(detailReply, &QNetworkReply::finished, this,
                    [this, detailReply, currentRatingKey]() {
                detailReply->deleteLater();
                if (detailReply->error() != QNetworkReply::NoError) {
                    if (detailReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                        handle498([this, currentRatingKey]{ load_next_episode(currentRatingKey); }); return;
                    }
                    emit nextEpisodeReady(QVariantMap{}); return;
                }
                QJsonArray arr = QJsonDocument::fromJson(detailReply->readAll())
                                 .object()["MediaContainer"].toObject()["Metadata"].toArray();
                if (arr.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }
                emit nextEpisodeReady(buildItemDetail(arr[0].toObject()));
            });
        });
    });
}

// ---------------------------------------------------------------------------
// NFC card resolution
//
// An NFC card stores a Plex guid verbatim (e.g. "plex://show/5f57bdaf…"), never
// a ratingKey: guids survive library re-scans and moves between servers, which a
// physical card on a shelf needs and a ratingKey cannot promise.
//
// Resolution starts with an unscoped /library/all?guid= query. Unscoped matters
// twice over: it searches every section, so the card says *what* to play and we
// decide *where* it lives, and it needs no "type" hint (a section-scoped query
// would require type=4 to match episodes).
//
// That query identifies the item but never returns a playable one: /library/all
// omits Media/Part unless a type= filter is supplied, and the type is exactly
// what we are asking it for. So the chosen item is always re-fetched by
// ratingKey, which does carry Media.
//
// Verified against PMS 2026-08-20 at movie/show/season/episode level. External
// ids (imdb://, tmdb://, tvdb://) do NOT resolve through this filter even though
// they appear in the item's Guid[] array — only plex:// guids work.
// ---------------------------------------------------------------------------

// Fetches an item's children as formatItem maps. Errors yield an empty list —
// every caller here treats "no children" and "couldn't fetch children" the same.
void PlexBackend::fetchChildren(const QString &ratingKey,
                                std::function<void(const QVariantList &)> callback) {
    auto *reply = plexGet(QUrl(serverUrl() + "/library/metadata/" + ratingKey + "/children"),
                          serverToken());
    connect(reply, &QNetworkReply::finished, this, [this, reply, callback]() {
        reply->deleteLater();
        QVariantList out;
        if (reply->error() == QNetworkReply::NoError) {
            QJsonArray meta = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
            for (const auto &mv : meta) out.append(formatItem(mv.toObject()));
        }
        callback(out);
    });
}

// Every episode under a show or season, in season/episode order. flattenSeasons
// is a no-op when the children are already episodes, so one path serves both.
void PlexBackend::fetchEpisodePool(const QString &scopeRatingKey,
                                   std::function<void(const QVariantList &)> callback) {
    fetchChildren(scopeRatingKey, [this, callback](const QVariantList &children) {
        if (children.isEmpty()) { callback({}); return; }
        flattenSeasons(children, callback);
    });
}

// Picks the episode an on-deck (default) show/season card should play.
//
// Derived from the pool rather than /library/metadata/{key}/onDeck, for two
// reasons: that endpoint 404s outright when a show has nothing on deck (fully
// unwatched or fully watched), and load_on_deck_for only reports episodes with
// viewOffset > 0, so it answers "what's part-watched", not "what's next". The
// pool is already in season/episode order, so first-in-progress →
// first-unwatched → first is exactly on-deck.
QVariantMap PlexBackend::pickOnDeckEpisode(const QVariantList &pool) {
    if (pool.isEmpty()) return {};
    for (const auto &v : pool) {
        if (v.toMap()["viewOffset"].toInt() > 0) return v.toMap();
    }
    for (const auto &v : pool) {
        if (v.toMap()["viewCount"].toInt() == 0) return v.toMap();
    }
    return pool.first().toMap();
}

// Draws the next episode for a shuffle card.
//
// A bag — a shuffled permutation played to exhaustion, then reshuffled — rather
// than an independent random draw each time. Independent draws repeat and clump
// badly over the hours a jukebox card runs, and because shuffle playback reports
// no timeline there is no watched state to fall back on for variety. The bag is
// rebuilt when the card's scope changes or the permutation runs out, which also
// bounds how stale it can get if the library changes mid-session.
QString PlexBackend::takeFromShuffleBag(const QString &scopeRatingKey,
                                        const QVariantList &pool) {
    if (pool.isEmpty()) return {};

    if (m_shuffleScope != scopeRatingKey || m_shuffleBag.isEmpty()) {
        m_shuffleScope = scopeRatingKey;
        m_shuffleBag.clear();
        for (const auto &v : pool) {
            const QString key = v.toMap()["ratingKey"].toString();
            if (!key.isEmpty()) m_shuffleBag.append(key);
        }
        // Fisher-Yates.
        for (qsizetype i = m_shuffleBag.size() - 1; i > 0; --i)
            m_shuffleBag.swapItemsAt(i, QRandomGenerator::global()->bounded(int(i) + 1));

        // Don't let a reshuffle replay the episode that just finished.
        if (m_shuffleBag.size() > 1 && m_shuffleBag.constLast() == m_lastShuffledKey)
            m_shuffleBag.swapItemsAt(m_shuffleBag.size() - 1, 0);

        qDebug("[Plex] Shuffle bag rebuilt for scope %s — %lld episodes",
               qPrintable(scopeRatingKey), qlonglong(m_shuffleBag.size()));
    }

    // Drawn from the back so the swap above targets the next one out.
    m_lastShuffledKey = m_shuffleBag.takeLast();
    return m_lastShuffledKey;
}

// Loads a chosen episode's full detail and emits it as the card's result.
void PlexBackend::emitCardDetail(const QString &ratingKey, bool trackProgress,
                                 const QString &scopeRatingKey) {
    auto *reply = plexGet(playableMetadataUrl(serverUrl(), ratingKey), serverToken());
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, trackProgress, scopeRatingKey]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit cardError(QStringLiteral("COULD NOT LOAD ITEM")); return;
        }
        QJsonArray arr = QJsonDocument::fromJson(reply->readAll())
                         .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (arr.isEmpty()) { emit cardError(QStringLiteral("COULD NOT LOAD ITEM")); return; }
        QVariantMap detail = buildItemDetail(arr[0].toObject());
        if (detail.isEmpty()) {
            emit cardError(QStringLiteral("THIS ITEM HAS NO PLAYABLE MEDIA")); return;
        }
        detail["trackProgress"] = trackProgress;
        // Non-empty only for a shuffle card: it tells the Player which show or
        // season to draw the next episode from when this one ends.
        detail["cardScope"] = scopeRatingKey;
        emit cardItemReady(detail);
    });
}

// Same fetch, reported through the signal the Player's autoplay already handles.
// An empty map means "nothing to advance to", which the Player treats as the end.
void PlexBackend::emitNextEpisode(const QString &ratingKey) {
    if (ratingKey.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }
    auto *reply = plexGet(playableMetadataUrl(serverUrl(), ratingKey), serverToken());
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit nextEpisodeReady(QVariantMap{}); return;
        }
        QJsonArray arr = QJsonDocument::fromJson(reply->readAll())
                         .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (arr.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }
        emit nextEpisodeReady(buildItemDetail(arr[0].toObject()));
    });
}

void PlexBackend::load_random_episode(const QString &scopeRatingKey) {
    if (scopeRatingKey.isEmpty()) { emit nextEpisodeReady(QVariantMap{}); return; }
    fetchEpisodePool(scopeRatingKey, [this, scopeRatingKey](const QVariantList &pool) {
        emitNextEpisode(takeFromShuffleBag(scopeRatingKey, pool));
    });
}

// A guard, not a policy: a queue is just a list of ratingKeys, but a very large
// collection of shows would otherwise fan out into thousands of entries — and
// every one of them was a request. Nothing real comes close.
static constexpr int kMaxQueueItems = 2000;

// Expands a PLAY ALL / SHUFFLE selection into what actually plays.
//
// Shows are the only rows that need expanding: seasons were already flattened
// when the list was loaded, so everything else is a leaf. flattenSeasons itself
// can't do this job — it builds the *displayed* list, and expanding shows there
// would make a collection of shows browse as a wall of episodes.
//
// The shows fan out in parallel into ordered slots, so a collection's episodes
// stay grouped by show, in season/episode order, however the replies land. A
// show whose fetch fails contributes nothing and never stalls the queue:
// fetchChildren reports an empty list on error rather than not reporting.
void PlexBackend::expand_queue(const QVariantList &items) {
    int showCount = 0;
    for (const auto &v : items) {
        if (v.toMap()["type"].toString() == QLatin1String("show")) showCount++;
    }

    // No shows: the selection is already the queue, so answer without a round trip.
    if (showCount == 0) {
        QStringList keys;
        for (const auto &v : items) {
            const QString key = v.toMap()["ratingKey"].toString();
            if (!key.isEmpty()) keys.append(key);
        }
        emit queueReady(keys);
        return;
    }

    auto *keySlots =  new QList<QStringList>(items.size());
    auto *pending = new int(showCount);

    for (int i = 0; i < items.size(); i++) {
        const QVariantMap item = items[i].toMap();
        const QString key = item["ratingKey"].toString();
        if (item["type"].toString() != QLatin1String("show")) {
            if (!key.isEmpty()) (*keySlots)[i] = QStringList{key};
            continue;
        }
        const int idx = i;
        fetchEpisodePool(key, [this, keySlots, pending, idx](const QVariantList &pool) {
            QStringList episodes;
            for (const auto &v : pool) {
                const QString epKey = v.toMap()["ratingKey"].toString();
                if (!epKey.isEmpty()) episodes.append(epKey);
            }
            (*keySlots)[idx] = episodes;
            if (--(*pending) == 0) {
                QStringList result;
                for (const auto &bucket : *keySlots) result.append(bucket);
                if (result.size() > kMaxQueueItems) {
                    qWarning("[Plex] queue truncated from %lld to %d items",
                             qlonglong(result.size()), kMaxQueueItems);
                    result = result.mid(0, kMaxQueueItems);
                }
                emit queueReady(result);
                delete keySlots;
                delete pending;
            }
        });
    }
}

// A queue's order is decided in QML from rows that are already loaded, so this
// only has to resolve one ratingKey — which emitNextEpisode already does, through
// the signal the Player's advance path consumes. An empty key (queue exhausted)
// reports an empty map, which the Player treats as the end.
void PlexBackend::load_queue_item(const QString &ratingKey) {
    emitNextEpisode(ratingKey);
}

void PlexBackend::resolve_card(const QString &guid, const QString &mode) {
    if (guid.isEmpty()) { emit cardError(QStringLiteral("THIS CARD HAS NO PLEX ITEM")); return; }
    const QString uri = serverUrl(), token = serverToken();
    if (uri.isEmpty() || token.isEmpty()) {
        emit cardError(QStringLiteral("NOT SIGNED IN TO PLEX")); return;
    }

    // A shuffle card is a jukebox: it must not disturb the show's real progress,
    // so its playback reports no timeline at all (see Player.qml trackProgress).
    const bool trackProgress = (mode != QLatin1String("shuffle"));

    QUrl url(uri + "/library/all");
    QUrlQuery q;
    q.addQueryItem("guid", guid);
    url.setQuery(q);

    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, guid, mode, trackProgress]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, guid, mode]{ resolve_card(guid, mode); }); return;
            }
            emit cardError(QStringLiteral("PLEX SERVER UNREACHABLE")); return;
        }
        QJsonArray arr = QJsonDocument::fromJson(reply->readAll())
                         .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (arr.isEmpty()) {
            // Also the "this user can't see it" case: Plex filters by the token's
            // access rather than returning 403, so a permission miss looks the same.
            emit cardError(QStringLiteral("NOT FOUND ON THIS SERVER")); return;
        }

        const QJsonObject meta = arr[0].toObject();
        const QString type = meta["type"].toString();
        const QString ratingKey = meta["ratingKey"].toString();
        qDebug() << "[Plex] Card resolved —" << type << meta["title"].toString()
                 << "| mode:" << (mode.isEmpty() ? QStringLiteral("(default)") : mode);

        // The guid query identifies the item but cannot play it: /library/all omits
        // Media/Part unless given a type= filter, and the type isn't known until
        // this response arrives. So every path re-fetches the chosen item by
        // ratingKey, which always carries Media. Shows and seasons additionally
        // have to be resolved down to an episode first — buildItemDetail on one of
        // them returns an empty map that would read as a generic failure.
        if (type == QLatin1String("movie") || type == QLatin1String("episode")
            || type == QLatin1String("clip")) {
            // No scope: a single item has nothing to shuffle within.
            emitCardDetail(ratingKey, trackProgress, QString());
            return;
        }

        if (type != QLatin1String("season") && type != QLatin1String("show")) {
            emit cardError(QStringLiteral("UNSUPPORTED ITEM TYPE"));
            return;
        }

        const bool shuffle = (mode == QLatin1String("shuffle"));
        fetchEpisodePool(ratingKey, [this, ratingKey, shuffle, trackProgress](const QVariantList &pool) {
            if (pool.isEmpty()) { emit cardError(QStringLiteral("NO EPISODES FOUND")); return; }
            if (shuffle) {
                // The first episode is drawn from the same bag the autoplay
                // advance draws from, so a card's whole run is one permutation
                // rather than a random first pick followed by a separate cycle.
                // The scope travels with the detail so the Player can ask for the
                // next draw when this episode ends.
                emitCardDetail(takeFromShuffleBag(ratingKey, pool), trackProgress, ratingKey);
                return;
            }
            const QVariantMap pick = pickOnDeckEpisode(pool);
            if (pick.isEmpty()) { emit cardError(QStringLiteral("NO EPISODES FOUND")); return; }
            emitCardDetail(pick["ratingKey"].toString(), trackProgress, QString());
        });
    });
}

// An NFC card can also name a whole set. Its ref carries the ratingKey rather
// than a guid: collections and playlists are server-local, user-created objects
// with no metadata-agent guid to be portable with, so a server-local id costs
// nothing and buys a one-request resolve.
//
// The rows come back in the same shape the list view hands to expand_queue —
// formatItem plus flattenSeasons, exactly as load_collection_items and
// load_playlist_items build them — so the card path and the in-app PLAY ALL /
// SHUFFLE rows expand and order a set identically.
void PlexBackend::resolve_card_queue(const QString &ref) {
    static const QString kCollectionPrefix = QStringLiteral("plex://collection/");
    static const QString kPlaylistPrefix   = QStringLiteral("plex://playlist/");

    QString path;
    if (ref.startsWith(kCollectionPrefix))
        path = "/library/collections/" + ref.mid(kCollectionPrefix.size()) + "/items";
    else if (ref.startsWith(kPlaylistPrefix))
        path = "/playlists/" + ref.mid(kPlaylistPrefix.size()) + "/items";
    else { emit cardError(QStringLiteral("UNSUPPORTED ITEM TYPE")); return; }

    const QString uri = serverUrl(), token = serverToken();
    if (uri.isEmpty() || token.isEmpty()) {
        emit cardError(QStringLiteral("NOT SIGNED IN TO PLEX")); return;
    }

    auto *reply = plexGet(QUrl(uri + path), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, ref]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ref]{ resolve_card_queue(ref); }); return;
            }
            // A deleted collection or playlist 404s here rather than answering
            // empty, so it has to read as the same "gone" message.
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 404) {
                emit cardError(QStringLiteral("NOT FOUND ON THIS SERVER")); return;
            }
            emit cardError(QStringLiteral("PLEX SERVER UNREACHABLE")); return;
        }
        QJsonArray metadata = QJsonDocument::fromJson(reply->readAll())
                              .object()["MediaContainer"].toObject()["Metadata"].toArray();
        if (metadata.isEmpty()) {
            // Also the "this user can't see it" case: Plex filters by the token's
            // access rather than returning 403, so a permission miss looks the same.
            emit cardError(QStringLiteral("NOT FOUND ON THIS SERVER")); return;
        }
        QVariantList items;
        for (const auto &mv : metadata) items.append(formatItem(mv.toObject()));
        flattenSeasons(items, [this](const QVariantList &flat) {
            qDebug() << "[Plex] Card resolved — set of" << flat.size() << "rows";
            emit cardQueueReady(flat);
        });
    });
}

// The query the decision and the stream request share.
static QUrlQuery transcodeQuery(const QString &ratingKey, const QString &sessionId,
                                const QString &quality, const QString &clientId,
                                const QString &audioId, const QString &subtitleId,
                                int offsetMs) {
    QUrlQuery q;
    q.addQueryItem("hasMDE",      "1");
    q.addQueryItem("path",        "/library/metadata/" + ratingKey);
    q.addQueryItem("mediaIndex",  "0");
    q.addQueryItem("partIndex",   "0");
    q.addQueryItem("protocol",    "hls");
    q.addQueryItem("fastSeek",    "1");
    q.addQueryItem("copyts",      "1");
    q.addQueryItem("directPlay",  "0");
    q.addQueryItem("directStream","0");
    q.addQueryItem("maxVideoBitrate", quality);
    q.addQueryItem("subtitleSize","100");
    q.addQueryItem("audioBoost",  "100");
    q.addQueryItem("session",     sessionId);
    // "Chrome" selects a well-known server-side transcode profile that defines
    // target codecs/containers. This is separate from the X-Plex-Platform header
    // (which identifies the calling application for auth/logging purposes).
    q.addQueryItem("X-Plex-Platform", "Chrome");
    q.addQueryItem("X-Plex-Client-Identifier", clientId);
    if (offsetMs > 0)
        q.addQueryItem("offset", QString::number(offsetMs / 1000));
    if (!audioId.isEmpty())
        q.addQueryItem("audioStreamID", audioId);
    if (!subtitleId.isEmpty() && subtitleId != "0") {
        q.addQueryItem("subtitleStreamID", subtitleId);
        q.addQueryItem("subtitles", "burn");
    }
    return q;
}

void PlexBackend::request_transcode(const QString &ratingKey, const QString &partKey,
                                    const QString &sessionId,
                                    const QString &audioId, const QString &subtitleId,
                                    int offsetMs) {
    const QString uri = serverUrl(), token = serverToken(), quality = videoQuality();
    qInfo("[Plex] playback TRANSCODE for %s at offset %d s, cap %s kbps",
          qPrintable(ratingKey), offsetMs / 1000, qPrintable(quality));

    // hasMDE=1 promises the server the client consults the Media Decision
    // Engine itself; skip it and the server reuses its last decision for this
    // client, made before any subtitle was chosen. The stream is asked for
    // whatever the decision returns -- a pre-flight must not cost the viewer
    // the programme.
    QUrl decide(uri + "/video/:/transcode/universal/decision");
    decide.setQuery(transcodeQuery(ratingKey, sessionId, quality, clientId(),
                                   audioId, subtitleId, offsetMs));
    QNetworkRequest dreq = plexRequest(decide, token);
    dreq.setRawHeader("X-Plex-Platform", "Chrome");
    auto *decision = m_nam->get(dreq);
    ignoreSslErrors(decision);
    connect(decision, &QNetworkReply::finished, this,
            [this, decision, ratingKey, partKey, sessionId, audioId, subtitleId, offsetMs]() {
        decision->deleteLater();
        startTranscode(ratingKey, partKey, sessionId, audioId, subtitleId, offsetMs);
    });
}

void PlexBackend::startTranscode(const QString &ratingKey, const QString &partKey,
                                 const QString &sessionId,
                                 const QString &audioId, const QString &subtitleId,
                                 int offsetMs) {
    const QString uri = serverUrl(), token = serverToken(), quality = videoQuality();
    QUrl url(uri + "/video/:/transcode/universal/start.m3u8");
    url.setQuery(transcodeQuery(ratingKey, sessionId, quality, clientId(),
                                audioId, subtitleId, offsetMs));

    // Build the request with Chrome as the platform in the header too, so it
    // matches the query param. Plex uses the Chrome profile for transcoding.
    QNetworkRequest req = plexRequest(url, token);
    req.setRawHeader("X-Plex-Platform", "Chrome");
    auto *reply = m_nam->get(req);
    ignoreSslErrors(reply);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, token, ratingKey, partKey, sessionId, audioId, subtitleId, offsetMs]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, ratingKey, partKey, sessionId, audioId, subtitleId, offsetMs]{
                    request_transcode(ratingKey, partKey, sessionId, audioId, subtitleId, offsetMs);
                }); return;
            }
            emit errorOccurred("TRANSCODE FAILED: " + reply->errorString()); return;
        }
        // The server returns a master m3u8 with a relative variant URL.
        // Parse it to find the first non-comment line, then resolve to absolute.
        QByteArray body = reply->readAll();
        QString variantPath;
        for (const QString &line : QString::fromUtf8(body).split('\n')) {
            QString t = line.trimmed();
            if (!t.isEmpty() && !t.startsWith('#')) { variantPath = t; break; }
        }
        QString streamUrl;
        if (!variantPath.isEmpty()) {
            QUrl base = reply->url();
            base.setQuery(QString());
            QUrl resolved = base.resolved(QUrl(variantPath));
            streamUrl = resolved.toString();
        } else {
            streamUrl = reply->url().toString();
        }
        qInfo("[Plex] transcode stream for mpv: %s", qPrintable(loggableUrl(streamUrl)));
        emit streamUrlReady(streamUrl, token);
    });
}

void PlexBackend::update_timeline(const QString &ratingKey, const QString &partKey,
                                  const QString &state, int timeMs, int durationMs) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/:/timeline");
    QUrlQuery q;
    q.addQueryItem("ratingKey", ratingKey);
    q.addQueryItem("key",       "/library/metadata/" + ratingKey);
    q.addQueryItem("state",     state);
    q.addQueryItem("time",      QString::number(timeMs));
    q.addQueryItem("duration",  QString::number(durationMs));
    q.addQueryItem("hasMDE",    "1");
    q.addQueryItem("X-Plex-Client-Identifier", clientId());
    url.setQuery(q);
    // Fire-and-forget
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
}

void PlexBackend::set_audio_stream(const QString &streamId, const QString &partId) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/library/parts/" + partId);
    QUrlQuery q; q.addQueryItem("audioStreamID", streamId); url.setQuery(q);
    auto *reply = plexPut(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, partId]() {
        reply->deleteLater();
        emit audioStreamSet(partId);
    });
}

void PlexBackend::set_subtitle_stream(const QString &streamId, const QString &partId) {
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/library/parts/" + partId);
    QUrlQuery q; q.addQueryItem("subtitleStreamID", streamId); url.setQuery(q);
    auto *reply = plexPut(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, partId]() {
        reply->deleteLater();
        emit subtitleStreamSet(partId);
    });
}

// ---------------------------------------------------------------------------
// Live TV (minimal — watch live channels only, no DVR/recording features)
//
// NOTE: the live endpoints below are reverse-engineered/version-sensitive (the
// bundled openapi documents the shapes but real PMS responses vary). Each parse
// logs its raw input on miss so field mappings can be confirmed against a live
// DVR server (see the plan's verification step). The channel list is built from
// the EPG lineup; tuning produces an HLS transcode reusing the same master-m3u8
// parse + streamUrlReady hand-off as request_transcode.
// ---------------------------------------------------------------------------

void PlexBackend::load_live_channels() {
    QString uri = serverUrl(), token = serverToken();
    if (uri.isEmpty()) { emit errorOccurred("NO SERVER CONFIGURED"); return; }

    auto *reply = plexGet(QUrl(uri + "/livetv/dvrs"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, uri, token]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this]{ load_live_channels(); }); return;
            }
            emit errorOccurred("LOAD DVRS FAILED: " + reply->errorString()); return;
        }
        QJsonObject mc = QJsonDocument::fromJson(reply->readAll())
                         .object()["MediaContainer"].toObject();
        // The Dvr array can mix the EPG-backed DVR (carries a "lineup" URI) with
        // raw tuner devices. Pick the one with a lineup — that's what we tune.
        QString lineup;
        for (const auto &dv : mc["Dvr"].toArray()) {
            QJsonObject d = dv.toObject();
            if (!d["lineup"].toString().isEmpty()) {
                m_liveDvrId = d["key"].toString();
                lineup      = d["lineup"].toString();
                break;
            }
        }
        if (m_liveDvrId.isEmpty() || lineup.isEmpty()) {
            qDebug() << "[Plex] No tunable DVR/lineup in /livetv/dvrs";
            emit liveChannelsLoaded(QVariantList{});
            return;
        }

        // Resolve channel names/numbers via the EPG media provider's proxied
        // "lineups/dvr/channels" route — the same one Plex Web uses. PMS forbids
        // managed/restricted Home users from the raw /livetv/epg/* endpoints (403),
        // but routes everyone through this provider-proxy path uniformly, so it
        // works regardless of account type.
        auto *provReply = plexGet(QUrl(uri + "/media/providers"), token);
        connect(provReply, &QNetworkReply::finished, this, [this, uri, token, provReply]() {
            provReply->deleteLater();
            if (provReply->error() != QNetworkReply::NoError) {
                emit errorOccurred("LOAD PROVIDERS FAILED: " + provReply->errorString()); return;
            }
            QJsonArray providers = QJsonDocument::fromJson(provReply->readAll())
                                    .object()["MediaContainer"].toObject()["MediaProvider"].toArray();
            QString providerId;
            for (const auto &pv : providers) {
                QJsonObject p = pv.toObject();
                if (p["protocols"].toString().contains("livetv")) {
                    providerId = p["identifier"].toString();
                    break;
                }
            }
            if (providerId.isEmpty()) {
                qDebug() << "[Plex] No livetv media provider in /media/providers";
                emit liveChannelsLoaded(QVariantList{});
                return;
            }

            auto *chReply = plexGet(QUrl(uri + "/" + providerId + "/lineups/dvr/channels"), token);
            connect(chReply, &QNetworkReply::finished, this, [this, chReply]() {
                chReply->deleteLater();
                if (chReply->error() != QNetworkReply::NoError) {
                    emit errorOccurred("LOAD CHANNELS FAILED: " + chReply->errorString()); return;
                }
                QByteArray body = chReply->readAll();
                QJsonObject cmc = QJsonDocument::fromJson(body)
                                  .object()["MediaContainer"].toObject();
                QVariantList channels;
                for (const auto &cv : cmc["Channel"].toArray()) {
                    QJsonObject c = cv.toObject();
                    QString id    = c["id"].toString();
                    if (id.isEmpty()) continue;
                    QString number = c["vcn"].toString();
                    QString name   = c["title"].toString(c["callSign"].toString());
                    channels.append(QVariantMap{
                        {"channelId", id},
                        {"number",    number},
                        {"title",     name.toUpper()},
                    });
                }
                if (channels.isEmpty())
                    qDebug() << "[Plex] Live lineup parsed empty — raw:" << body.left(800);
                emit liveChannelsLoaded(channels);
            });
        });
    });
}

void PlexBackend::tune_channel(const QString &channelId, const QString &sessionId) {
    QString uri = serverUrl(), token = serverToken();
    if (m_liveDvrId.isEmpty()) { emit errorOccurred("NO LIVE DVR"); return; }

    QUrl url(uri + "/livetv/dvrs/" + m_liveDvrId + "/channels/" + channelId + "/tune");
    QUrlQuery q;
    q.addQueryItem("X-Plex-Client-Identifier",  clientId());
    q.addQueryItem("X-Plex-Session-Identifier", sessionId);
    url.setQuery(q);
    auto *reply = plexPost(url, token);
    connect(reply, &QNetworkReply::finished, this,
            [this, reply, channelId, sessionId]() {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 498) {
                handle498([this, channelId, sessionId]{ tune_channel(channelId, sessionId); }); return;
            }
            emit errorOccurred("TUNE FAILED: " + reply->errorString()); return;
        }
        QByteArray body = reply->readAll();
        QJsonObject mc = QJsonDocument::fromJson(body).object()["MediaContainer"].toObject();

        // The grab operation's Metadata (a single object, not an array) carries the
        // playable live-session key, e.g. "/livetv/sessions/{uuid}". That's the path
        // we hand to the universal transcoder and report the timeline against, plus
        // the airing's ratingKey/duration that the keep-alive needs. A failed tune
        // (busy tuner / no signal) returns size 0 with a "message".
        QJsonObject meta;
        QJsonArray subs = mc["MediaSubscription"].toArray();
        if (!subs.isEmpty()) {
            QJsonArray ops = subs[0].toObject()["MediaGrabOperation"].toArray();
            if (!ops.isEmpty()) meta = ops[0].toObject()["Metadata"].toObject();
        }
        QString livePath = meta["key"].toString();
        if (livePath.isEmpty()) {
            QString msg = mc["message"].toString();
            qDebug() << "[Plex] Tune produced no stream — raw:" << body.left(600);
            emit errorOccurred("TUNE FAILED: " + (msg.isEmpty() ? QString("no playable stream") : msg));
            return;
        }
        m_liveTimelineKey = livePath;
        m_liveRatingKey   = meta["ratingKey"].toVariant().toString();
        m_liveDurationMs  = meta["duration"].toInt();
        m_liveSessionId   = sessionId;
        m_liveStartedMs   = QDateTime::currentMSecsSinceEpoch();

        // Start the HLS transcode against the tuned path. Reuses the universal
        // transcoder + master-m3u8 parse from request_transcode.
        QString uri = serverUrl(), token = serverToken();
        QString quality = videoQuality();
        QUrl startUrl(uri + "/video/:/transcode/universal/start.m3u8");
        QUrlQuery sq;
        sq.addQueryItem("hasMDE",       "1");
        sq.addQueryItem("path",         livePath);
        sq.addQueryItem("mediaIndex",   "0");
        sq.addQueryItem("partIndex",    "0");
        sq.addQueryItem("protocol",     "hls");
        sq.addQueryItem("directPlay",   "0");
        sq.addQueryItem("directStream", "0");
        // Live always transcodes; cap bitrate when the user picked a fixed quality.
        if (quality != "auto") sq.addQueryItem("maxVideoBitrate", quality);
        sq.addQueryItem("subtitleSize", "100");
        sq.addQueryItem("audioBoost",   "100");
        sq.addQueryItem("session",      sessionId);
        sq.addQueryItem("X-Plex-Platform", "Chrome");
        sq.addQueryItem("X-Plex-Client-Identifier",  clientId());
        sq.addQueryItem("X-Plex-Session-Identifier", sessionId);
        startUrl.setQuery(sq);

        QNetworkRequest req = plexRequest(startUrl, token);
        req.setRawHeader("X-Plex-Platform", "Chrome");
        auto *startReply = m_nam->get(req);
        ignoreSslErrors(startReply);
        connect(startReply, &QNetworkReply::finished, this, [this, startReply, token]() {
            startReply->deleteLater();
            if (startReply->error() != QNetworkReply::NoError) {
                emit errorOccurred("LIVE STREAM FAILED: " + startReply->errorString()); return;
            }
            QByteArray sbody = startReply->readAll();
            QString variantPath;
            for (const QString &line : QString::fromUtf8(sbody).split('\n')) {
                QString t = line.trimmed();
                if (!t.isEmpty() && !t.startsWith('#')) { variantPath = t; break; }
            }
            QString streamUrl;
            if (!variantPath.isEmpty()) {
                QUrl base = startReply->url();
                base.setQuery(QString());
                streamUrl = base.resolved(QUrl(variantPath)).toString();
            } else {
                streamUrl = startReply->url().toString();
            }
            qDebug() << "[Plex] Live stream URL for mpv:" << streamUrl;
            emit streamUrlReady(streamUrl, token);
        });
    });
}

void PlexBackend::update_live_timeline(const QString &state) {
    if (m_liveTimelineKey.isEmpty()) return;
    QString uri = serverUrl(), token = serverToken();
    // The ratingKey + session + an advancing time are what let Plex match this
    // timeline to the active airing and keep the DVR grab rolling. Without them the
    // grab is reaped after a few minutes and the HLS playlist starts returning 404.
    qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - m_liveStartedMs;
    if (elapsed < 0) elapsed = 0;
    if (m_liveDurationMs > 0 && elapsed > m_liveDurationMs) elapsed = m_liveDurationMs;
    QUrl url(uri + "/:/timeline");
    QUrlQuery q;
    q.addQueryItem("ratingKey", m_liveRatingKey);
    q.addQueryItem("key",       m_liveTimelineKey);
    q.addQueryItem("state",     state);
    q.addQueryItem("time",      QString::number(elapsed));
    q.addQueryItem("duration",  QString::number(m_liveDurationMs));
    q.addQueryItem("hasMDE",    "1");
    q.addQueryItem("X-Plex-Session-Identifier", m_liveSessionId);
    q.addQueryItem("X-Plex-Client-Identifier",  clientId());
    url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
    // Releasing the tuner ends this session; forget the key so a stray timer tick
    // can't re-ping a dead session.
    if (state == "stopped") m_liveTimelineKey.clear();
}

QString PlexBackend::video_quality() const {
    return videoQuality();
}

void PlexBackend::stop_transcode(const QString &sessionId) {
    if (sessionId.isEmpty()) return;
    QString uri = serverUrl(), token = serverToken();
    QUrl url(uri + "/video/:/transcode/universal/stop");
    QUrlQuery q;
    q.addQueryItem("session", sessionId);
    q.addQueryItem("X-Plex-Client-Identifier", clientId());
    url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, sessionId]() {
        reply->deleteLater();
        emit transcodeStopped(sessionId);
    });
}

void PlexBackend::stop_live_session(const QString &sessionId) {
    QString uri = serverUrl(), token = serverToken();
    // Stop the universal transcode consuming the tuner. Also report the timeline
    // stopped (best effort) before forgetting the key, so the server reclaims the
    // tuner promptly instead of waiting for the idle timeout.
    update_live_timeline("stopped");
    if (sessionId.isEmpty()) return;
    QUrl url(uri + "/video/:/transcode/universal/stop");
    QUrlQuery q;
    q.addQueryItem("session", sessionId);
    q.addQueryItem("X-Plex-Client-Identifier", clientId());
    url.setQuery(q);
    auto *reply = plexGet(url, token);
    connect(reply, &QNetworkReply::finished, reply, &QNetworkReply::deleteLater);
}

// ---------------------------------------------------------------------------
// Settings dynamic options
// ---------------------------------------------------------------------------

void PlexBackend::getUsers() {
    QJsonObject auth = loadAuth();
    QVariantList options;
    for (const auto &v : auth["users"].toArray()) {
        QJsonObject u = v.toObject();
        options.append(QVariantMap{{"id",u["id"].toString()},{"label",u["title"].toString()}});
    }
    emit dynamicOptionsReady("current_user_id", options);

    // current_user_id is always visible once signed in, so this slot runs on every
    // Settings load — the place to hand Settings the cached Plex Pass state (its
    // dynamicOptions are rebuilt each time the screen is created). Answer from
    // the cache at once, then refresh in the background once per session, or
    // straight away when nothing is cached yet (a new sign-in, or an install
    // that predates the check). A change is re-emitted when the reply lands.
    emitCapabilities();
    if (!m_plexPassRefreshed || !auth.contains("account_plex_pass"))
        fetchPlexPass();
}

void PlexBackend::getServers() {
    QJsonObject auth = loadAuth();
    QJsonObject managed = auth["managed_user_tokens"].toObject();
    bool managedActive = !managed.isEmpty();
    QVariantList options;
    for (const auto &v : auth["servers"].toArray()) {
        QJsonObject s = v.toObject();
        QString mid = s["machineId"].toString();
        if (managedActive && !managed.contains(mid)) continue;
        options.append(QVariantMap{{"id", mid}, {"label", s["name"].toString()}});
    }
    emit dynamicOptionsReady("server_machine_id", options);
}

void PlexBackend::getVideoQualities() {
    QVariantList options = {
        QVariantMap{{"id","auto"}, {"label","Direct Play"}},
        QVariantMap{{"id","8000"}, {"label","8 Mbps (1080p)"}},
        QVariantMap{{"id","4000"}, {"label","4 Mbps (720p)"}},
        QVariantMap{{"id","2000"}, {"label","2 Mbps (480p)"}},
    };
    emit dynamicOptionsReady("video_quality", options);
}

void PlexBackend::get_resume_playback_options() {
    QVariantList options;
    QVariantMap ask; ask["id"] = "ask"; ask["label"] = "Ask";
    QVariantMap yes; yes["id"] = "yes"; yes["label"] = "Always";
    options << ask << yes;
    emit dynamicOptionsReady("resume_playback", options);
}

// Skip modes for the skip_credits setting: "off", "auto" (seek past the marker
// silently) or "button" (open the OSD with SKIP focused).
void PlexBackend::get_skip_credits_options() {
    emit dynamicOptionsReady("skip_credits", QVariantList{
        QVariantMap{{"id","off"},    {"label","Off"}},
        QVariantMap{{"id","auto"},   {"label","Auto"}},
        QVariantMap{{"id","button"}, {"label","Button"}},
    });
}

void PlexBackend::getLibraries() {
    QString uri = serverUrl(), token = serverToken();
    if (uri.isEmpty()) { emit dynamicOptionsReady("libraries", QVariantList{}); return; }
    QString machineId = loadAuth()["active_server_machine_id"].toString();
    auto *reply = plexGet(QUrl(uri + "/library/sections"), token);
    connect(reply, &QNetworkReply::finished, this, [this, reply, machineId]() {
        reply->deleteLater();
        QVariantList options;
        if (reply->error() == QNetworkReply::NoError) {
            QJsonArray sections = QJsonDocument::fromJson(reply->readAll())
                                  .object()["MediaContainer"].toObject()["Directory"].toArray();
            for (const auto &sv : sections) {
                QJsonObject s = sv.toObject();
                if (!kSupportedLibraryTypes.contains(s["type"].toString())) continue;
                QString key = s["key"].toString();
                QString id = machineId.isEmpty() ? key : machineId + "_" + key;
                options.append(QVariantMap{{"id",id},{"label",s["title"].toString().toUpper()}});
            }
        }
        emit dynamicOptionsReady("libraries", options);
    });
}

void PlexBackend::applyCurrentUserSetting() {
    QString userId = loadConfig()["modules"].toObject()
                     ["com.240mp.plex"].toObject()["current_user_id"].toString();
    if (userId.isEmpty()) return;

    // This runs from the app Settings screen, where the Plex views are not loaded
    // and so cannot prompt.  activateUser parks the user in m_pendingPinUserId and
    // Root.qml drains it on the next module entry, ahead of the auto_sign_in branch.
    activateUser(userId, QString(), [this](const QVariantList &accessibleServers) {
        QJsonObject a = loadAuth();
        QString curMid = a["active_server_machine_id"].toString();
        bool curAccessible = false;
        for (const auto &sv : accessibleServers)
            if (sv.toMap()["machineId"].toString() == curMid) { curAccessible = true; break; }

        if (!accessibleServers.isEmpty() && !curAccessible) {
            QVariantMap ns = accessibleServers[0].toMap();
            QString newMid = ns["machineId"].toString();
            a["active_server_uri"]        = ns["uri"].toString();
            a["active_server_machine_id"] = newMid;
            saveAuth(a);

            QJsonObject cfg = loadConfig();
            QJsonObject mods = cfg["modules"].toObject();
            QJsonObject plexCfg = mods["com.240mp.plex"].toObject();
            plexCfg["server_machine_id"] = newMid;
            mods["com.240mp.plex"] = plexCfg;
            cfg["modules"] = mods;
            saveConfig(cfg);
        }

        QVariantList serverOptions;
        for (const auto &sv : accessibleServers)
            serverOptions.append(QVariantMap{{"id", sv.toMap()["machineId"]},
                                             {"label", sv.toMap()["name"]}});
        emit dynamicOptionsReady("server_machine_id", serverOptions);
    });
}

void PlexBackend::applyCurrentServerSetting() {
    QString machineId = loadConfig()["modules"].toObject()
                        ["com.240mp.plex"].toObject()["server_machine_id"].toString();
    if (machineId.isEmpty()) return;
    QJsonObject auth = loadAuth();
    QJsonObject server;
    for (const auto &v : auth["servers"].toArray()) {
        if (v.toObject()["machineId"].toString() == machineId) { server = v.toObject(); break; }
    }
    if (server.isEmpty()) return;
    auth["active_server_uri"]        = server["uri"].toString();
    auth["active_server_machine_id"] = machineId;
    saveAuth(auth);
}

// ---------------------------------------------------------------------------
// reauth_select_user
// ---------------------------------------------------------------------------

// Backing out of a PIN prompt.  The current_user_id setting may already name the
// user we failed to switch to, so put it back to whoever is actually active —
// otherwise config claims a user the app never activated.
void PlexBackend::cancel_pending_pin() {
    m_pendingPinUserId.clear();

    QString activeId = loadAuth()["active_user_id"].toString();
    QJsonObject cfg = loadConfig();
    QJsonObject mods = cfg["modules"].toObject();
    QJsonObject plexCfg = mods["com.240mp.plex"].toObject();
    if (plexCfg["current_user_id"].toString() == activeId) return;

    plexCfg["current_user_id"] = activeId;
    mods["com.240mp.plex"] = plexCfg;
    cfg["modules"] = mods;
    saveConfig(cfg);
}

void PlexBackend::reauth_select_user(const QString &userId, const QString &pin) {
    activateUser(userId, pin, [this, userId](const QVariantList &accessibleServers) {
        QJsonObject a = loadAuth();
        QJsonObject cfg = loadConfig();
        QJsonObject mods = cfg["modules"].toObject();
        QJsonObject plexCfg = mods["com.240mp.plex"].toObject();
        plexCfg["current_user_id"] = userId;

        // Apply saved server, falling back to first accessible if current is unreachable
        QString machineId = plexCfg["server_machine_id"].toString();
        if (!machineId.isEmpty()) {
            bool found = false;
            for (const auto &sv : accessibleServers)
                if (sv.toMap()["machineId"].toString() == machineId) { found = true; break; }
            if (!found && !accessibleServers.isEmpty())
                machineId = accessibleServers[0].toMap()["machineId"].toString();
        }
        if (!machineId.isEmpty()) {
            for (const auto &sv : a["servers"].toArray()) {
                QJsonObject s = sv.toObject();
                if (s["machineId"].toString() == machineId) {
                    a["active_server_uri"]        = s["uri"].toString();
                    a["active_server_machine_id"] = machineId;
                    plexCfg["server_machine_id"]  = machineId;
                    break;
                }
            }
            saveAuth(a);
        }

        mods["com.240mp.plex"] = plexCfg;
        cfg["modules"] = mods;
        saveConfig(cfg);
        emit authSuccess();
    });
}

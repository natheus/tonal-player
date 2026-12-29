#include "SpotifyApi.h"
#include "AuthManager.h"

#include <QJSEngine>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QTimer>
#include <QUrlQuery>
#include <QJsonArray>
#include <QJsonObject>
#include <utility>

namespace {
const char *kApiBase = "https://api.spotify.com/v1/";

// Erros sempre aparecem; cada chamada com status só com QT_LOGGING_RULES="tonal.api.debug=true".
Q_LOGGING_CATEGORY(lcApi, "tonal.api", QtInfoMsg)

QVariant unwrapJs(const QVariant &v)
{
    if (v.metaType() == QMetaType::fromType<QJSValue>())
        return v.value<QJSValue>().toVariant();
    return v;
}

QString queryValue(const QVariant &raw)
{
    const QVariant v = unwrapJs(raw);
    if (v.metaType().id() == QMetaType::QVariantList || v.metaType().id() == QMetaType::QStringList) {
        QStringList parts;
        for (const QVariant &item : v.toList())
            parts << item.toString();
        return parts.join(QLatin1Char(','));
    }
    if (v.metaType().id() == QMetaType::Bool)
        return v.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    return v.toString();
}
} // namespace

SpotifyApi::SpotifyApi(QNetworkAccessManager *nam, AuthManager *auth, QObject *parent)
    : QObject(parent), m_nam(nam), m_auth(auth)
{
    connect(m_auth, &AuthManager::tokenRefreshed, this, &SpotifyApi::flushWaiting);
    // Outro app do painel pode ser de outra conta de desenvolvedor, com outra cota.
    connect(m_auth, &AuthManager::clientIdChanged, this, [this] { m_blockedUntil.clear(); });
    connect(m_auth, &AuthManager::authenticatedChanged, this, &SpotifyApi::clearCache);
}

QUrl SpotifyApi::buildUrl(const QString &path, const QVariantMap &query) const
{
    QUrl url;
    if (path.startsWith(QLatin1String("https://"))) {
        url = QUrl(path);
    } else {
        QString p = path;
        while (p.startsWith(QLatin1Char('/')))
            p.remove(0, 1);
        url = QUrl(QString::fromLatin1(kApiBase) + p);
    }
    if (!query.isEmpty()) {
        QUrlQuery q(url);
        for (auto it = query.constBegin(); it != query.constEnd(); ++it) {
            const QVariant v = unwrapJs(it.value());
            if (!v.isValid() || v.isNull())
                continue;
            q.removeAllQueryItems(it.key());
            q.addQueryItem(it.key(), QString::fromLatin1(QUrl::toPercentEncoding(queryValue(v))));
        }
        url.setQuery(q.query(QUrl::FullyEncoded), QUrl::StrictMode);
    }
    return url;
}

void SpotifyApi::get(const QString &path, const QVariantMap &query, Callback cb)
{
    enqueue({"GET", buildUrl(path, query), {}, std::move(cb)});
}

void SpotifyApi::put(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb)
{
    enqueue({"PUT", buildUrl(path, query), body.isNull() ? QByteArray() : body.toJson(QJsonDocument::Compact), std::move(cb)});
}

void SpotifyApi::post(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb)
{
    enqueue({"POST", buildUrl(path, query), body.isNull() ? QByteArray() : body.toJson(QJsonDocument::Compact), std::move(cb)});
}

void SpotifyApi::putJpeg(const QString &path, const QByteArray &base64, Callback cb)
{
    Pending p { "PUT", buildUrl(path, {}), base64, std::move(cb) };
    p.contentType = QStringLiteral("image/jpeg");
    enqueue(std::move(p));
}

void SpotifyApi::del(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb)
{
    enqueue({"DELETE", buildUrl(path, query), body.isNull() ? QByteArray() : body.toJson(QJsonDocument::Compact), std::move(cb)});
}

void SpotifyApi::call(const QString &method, const QString &path, const QVariantMap &query,
                      const QVariant &body, const QJSValue &callback)
{
    QJsonDocument doc;
    const QVariant b = unwrapJs(body);
    if (b.isValid() && !b.isNull())
        doc = QJsonDocument::fromVariant(b);

    QJSValue cbCopy = callback;
    QPointer<QJSEngine> engine = m_engine;
    Callback cb = [cbCopy, engine](int status, const QJsonDocument &resp) mutable {
        if (!cbCopy.isCallable() || !engine)
            return;
        QJSValue data;
        if (resp.isObject())
            data = engine->toScriptValue(resp.object());
        else if (resp.isArray())
            data = engine->toScriptValue(resp.array());
        else
            data = QJSValue(QJSValue::NullValue);
        const QJSValue result = cbCopy.call({QJSValue(status), data});
        if (result.isError())
            qWarning("Erro no callback QML: %s", qPrintable(result.toString()));
    };

    const QByteArray verb = method.toUpper().toLatin1();
    const QByteArray payload = doc.isNull() ? QByteArray() : doc.toJson(QJsonDocument::Compact);
    Pending p { verb, buildUrl(path, query), payload, std::move(cb) };
    // O que muda enquanto se ouve (player, histórico) e o coração de salvo ficam sempre frescos.
    p.cacheable = verb == "GET" && !p.url.path().startsWith(QLatin1String("/v1/me/player"))
                  && !p.url.path().endsWith(QLatin1String("/contains"));
    if (p.cacheable && m_auth->isAuthenticated()) {
        if (const Cached *hit = m_cache.object(p.url); hit && !hit->expires.hasExpired()) {
            // Adiado: quem chama conta com a resposta depois do retorno, como na rede.
            QTimer::singleShot(0, this, [cb = std::move(p.cb), data = hit->data] {
                cb(200, QJsonDocument::fromJson(qUncompress(data)));
            });
            return;
        }
    }
    enqueue(std::move(p));
}

void SpotifyApi::clearCache()
{
    m_cache.clear();
    ++m_cacheEpoch;
}

void SpotifyApi::enqueue(Pending p)
{
    if (!m_auth->isAuthenticated()) {
        if (p.cb)
            p.cb(401, {});
        return;
    }
    if (!m_auth->hasValidAccessToken()) {
        if (m_waiting.isEmpty()) {
            // Abre a conexão com a API enquanto o token é renovado: os pedidos saem assim que ele chegar.
            QSslConfiguration ssl = QSslConfiguration::defaultConfiguration();
            ssl.setAllowedNextProtocols({ QSslConfiguration::ALPNProtocolHTTP2, QSslConfiguration::NextProtocolHttp1_1 });
            m_nam->connectToHostEncrypted(QUrl(QString::fromLatin1(kApiBase)).host(), 443, ssl);
        }
        m_waiting.append(std::move(p));
        m_auth->refresh();
        return;
    }
    send(std::move(p));
}

void SpotifyApi::flushWaiting(bool tokenOk)
{
    const QList<Pending> waiting = std::exchange(m_waiting, {});
    for (const Pending &p : waiting) {
        if (tokenOk)
            send(p);
        else if (p.cb)
            p.cb(401, {});
    }
}

// Verbo + caminho sem os ids ("GET /v1/playlists/*"): o Spotify conta a cota por endpoint, não por item.
QString SpotifyApi::endpointKey(const QByteArray &verb, const QUrl &url)
{
    QStringList parts = url.path().split(QLatin1Char('/'));
    for (QString &part : parts) {
        if (part.size() == 22)   // ids do Spotify: 22 caracteres em base 62
            part = QStringLiteral("*");
    }
    return QString::fromLatin1(verb) + QLatin1Char(' ') + parts.join(QLatin1Char('/'));
}

void SpotifyApi::send(Pending p)
{
    const QString endpoint = endpointKey(p.verb, p.url);
    if (const auto it = m_blockedUntil.constFind(endpoint); it != m_blockedUntil.constEnd()) {
        const qint64 left = QDateTime::currentDateTimeUtc().secsTo(it.value());
        if (left > 0) {
            // Adiado: quem chama pode encadear o próximo pedido no callback.
            QTimer::singleShot(0, this, [this, p, endpoint, left] {
                if (p.cb)
                    p.cb(429, {});
                // O polling e as consultas a cada faixa ficam em silêncio: o aviso já saiu quando a cota acabou.
                if (!endpoint.startsWith(QLatin1String("GET /v1/me/player"))
                    && endpoint != QLatin1String("GET /v1/me/library/contains"))
                    emit quotaExceeded(int(left));
            });
            return;
        }
        m_blockedUntil.erase(it);
    }

    QNetworkRequest req(p.url);
    req.setRawHeader("Authorization", "Bearer " + m_auth->accessToken().toLatin1());
    req.setRawHeader("Accept", "application/json");
    if (!p.body.isEmpty())
        req.setHeader(QNetworkRequest::ContentTypeHeader, p.contentType);
    req.setTransferTimeout(20000);

    QNetworkReply *reply = nullptr;
    if (p.verb == "GET")
        reply = m_nam->get(req);
    else
        reply = m_nam->sendCustomRequest(req, p.verb, p.body);

    p.attempts++;
    p.cacheEpoch = m_cacheEpoch;
    const bool edits = p.verb != "GET" && !p.url.path().startsWith(QLatin1String("/v1/me/player"));
    connect(reply, &QNetworkReply::finished, this, [this, reply, p, endpoint, edits]() mutable {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray data = reply->readAll();
        if (edits)
            clearCache();
        if (status == 200 && p.cacheable && p.cacheEpoch == m_cacheEpoch) {
            auto *entry = new Cached { qCompress(data, 1), QDeadlineTimer(2 * 60 * 1000) };
            m_cache.insert(p.url, entry, entry->data.size());
        }

        if (status == 401 && p.attempts < 2) {
            // token expirou antes do previsto: renova e repete
            m_waiting.append(p);
            m_auth->refresh();
            return;
        }
        // Cota esgotada (ou uma espera longa demais para segurar o pedido): repetir não adianta e só gasta mais.
        const int retryAfter = qBound(1, reply->rawHeader("Retry-After").toInt(), 24 * 3600);
        const bool quota = status == 429
            && (retryAfter > 60
                || QJsonDocument::fromJson(data).object().value(QStringLiteral("error")).toObject()
                           .value(QStringLiteral("reason")).toString() == QLatin1String("QUOTA_EXCEEDED"));
        const int blockedFor = qMax(60, retryAfter);
        if (quota)
            m_blockedUntil.insert(endpoint, QDateTime::currentDateTimeUtc().addSecs(blockedFor));
        if (status == 429 && !quota && p.attempts < 4) {
            if (!m_rateLimited) {
                m_rateLimited = true;
                emit rateLimitedChanged();
            }
            QTimer::singleShot(retryAfter * 1000, this, [this, p]() mutable { send(std::move(p)); });
            return;
        }
        if ((status == 502 || status == 503) && p.attempts < 3) {
            QTimer::singleShot(800 * p.attempts, this, [this, p]() mutable { send(std::move(p)); });
            return;
        }

        if (m_rateLimited && status != 429) {
            m_rateLimited = false;
            emit rateLimitedChanged();
        }
        if (status == 401)
            emit unauthorized();
        const QString target = p.url.toString(QUrl::RemoveScheme | QUrl::RemoveAuthority);
        if (status >= 400 || status == 0) {
            const QByteArray detail = data.isEmpty() ? reply->errorString().toUtf8() : data.left(300);
            qCWarning(lcApi, "%s %s -> %d %s", p.verb.constData(), qPrintable(target), status,
                      detail.constData());
        } else {
            qCDebug(lcApi, "%s %s -> %d", p.verb.constData(), qPrintable(target), status);
        }

        if (p.cb)
            p.cb(status, data.isEmpty() ? QJsonDocument() : QJsonDocument::fromJson(data));
        if (quota)   // depois do callback: o aviso da cota fica no lugar do erro genérico da página
            emit quotaExceeded(blockedFor);
    });
}

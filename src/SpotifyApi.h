#pragma once

#include <QJSEngine>
#include <QJSValue>
#include <QDateTime>
#include <QHash>
#include <QJsonDocument>
#include <QObject>
#include <QPointer>
#include <QUrl>
#include <QVariant>
#include <functional>

class QNetworkAccessManager;
class AuthManager;

// Cliente fino da Spotify Web API (https://api.spotify.com/v1).
// - injeta o Bearer token
// - renova o token automaticamente em 401
// - respeita Retry-After em 429 e, com a cota esgotada (QUOTA_EXCEEDED), para de chamar o endpoint até ela voltar
// - expõe call() para o QML com callback JavaScript
class SpotifyApi : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool rateLimited READ isRateLimited NOTIFY rateLimitedChanged)

public:
    using Callback = std::function<void(int status, const QJsonDocument &doc)>;

    SpotifyApi(QNetworkAccessManager *nam, AuthManager *auth, QObject *parent = nullptr);

    void setJsEngine(QJSEngine *engine) { m_engine = engine; }
    bool isRateLimited() const { return m_rateLimited; }

    // path: "/me/player", "me/playlists" ou URL completa (links "next" de paginação)
    void get(const QString &path, const QVariantMap &query, Callback cb);
    void put(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb = {});
    void post(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb = {});
    void del(const QString &path, const QVariantMap &query, const QJsonDocument &body, Callback cb = {});

    // Para o QML: App.api.call("GET", "/me/playlists", {limit: 50}, null, function(status, data) {...})
    Q_INVOKABLE void call(const QString &method, const QString &path,
                          const QVariantMap &query = {}, const QVariant &body = {},
                          const QJSValue &callback = {});

signals:
    void rateLimitedChanged();
    void unauthorized();
    // A cota da conta de desenvolvedor acabou para um endpoint; volta em "seconds" segundos.
    void quotaExceeded(int seconds);

private:
    struct Pending {
        QByteArray verb;
        QUrl url;
        QByteArray body;
        Callback cb;
        int attempts = 0;
    };

    QUrl buildUrl(const QString &path, const QVariantMap &query) const;
    void enqueue(Pending p);
    void send(Pending p);
    void flushWaiting(bool tokenOk);
    static QString endpointKey(const QByteArray &verb, const QUrl &url);

    QNetworkAccessManager *m_nam;
    AuthManager *m_auth;
    QPointer<QJSEngine> m_engine;
    QList<Pending> m_waiting;   // aguardando refresh do token
    QHash<QString, QDateTime> m_blockedUntil;   // endpoint sem cota → quando volta
    bool m_rateLimited = false;
};

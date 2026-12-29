#include "Player.h"

#include "AuthManager.h"
#include "LibrespotProcess.h"
#include "SpotifyApi.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSettings>

#include <climits>
#include <utility>

namespace {

// Escolhe a menor imagem com largura >= minWidth (as imagens vêm da maior para a menor).
QString pickImage(const QJsonArray &images, int minWidth)
{
    QString best;
    int bestWidth = INT_MAX;
    for (const QJsonValue &v : images) {
        const QJsonObject img = v.toObject();
        const int w = img.value(QStringLiteral("width")).toInt(0);
        const QString url = img.value(QStringLiteral("url")).toString();
        if (w == 0 && best.isEmpty())
            best = url; // imagens de playlist às vezes vêm sem tamanho
        if (w >= minWidth && w < bestWidth) {
            best = url;
            bestWidth = w;
        }
    }
    if (best.isEmpty() && !images.isEmpty())
        best = images.first().toObject().value(QStringLiteral("url")).toString();
    return best;
}

QString joinArtists(const QJsonArray &artists)
{
    QStringList names;
    for (const QJsonValue &a : artists)
        names << a.toObject().value(QStringLiteral("name")).toString();
    return names.join(QStringLiteral(", "));
}

// Faixa da API no formato da fila e do showTrack.
QVariantMap simplifyItem(const QJsonObject &item)
{
    QVariantList artistList;
    QVariantMap m;
    m.insert(QStringLiteral("name"), item.value(QStringLiteral("name")).toString());
    m.insert(QStringLiteral("uri"), item.value(QStringLiteral("uri")).toString());
    m.insert(QStringLiteral("durationMs"), item.value(QStringLiteral("duration_ms")).toInt());
    if (item.contains(QStringLiteral("album"))) {
        const QJsonObject album = item.value(QStringLiteral("album")).toObject();
        m.insert(QStringLiteral("artists"), joinArtists(item.value(QStringLiteral("artists")).toArray()));
        for (const QJsonValue &a : item.value(QStringLiteral("artists")).toArray()) {
            const QJsonObject artist = a.toObject();
            artistList << QVariantMap {
                { QStringLiteral("name"), artist.value(QStringLiteral("name")).toString() },
                { QStringLiteral("id"), artist.value(QStringLiteral("id")).toString() },
                { QStringLiteral("uri"), artist.value(QStringLiteral("uri")).toString() },
            };
        }
        const QJsonArray images = album.value(QStringLiteral("images")).toArray();
        m.insert(QStringLiteral("albumName"), album.value(QStringLiteral("name")).toString());
        m.insert(QStringLiteral("albumUri"), album.value(QStringLiteral("uri")).toString());
        m.insert(QStringLiteral("coverUrl"), pickImage(images, 64));
        m.insert(QStringLiteral("coverUrlLarge"), pickImage(images, 300));
    } else { // episódio de podcast
        const QJsonObject show = item.value(QStringLiteral("show")).toObject();
        const QString name = show.value(QStringLiteral("name")).toString();
        const QJsonArray images = item.value(QStringLiteral("images")).toArray();
        artistList << QVariantMap { { QStringLiteral("name"), name } };
        m.insert(QStringLiteral("artists"), name);
        m.insert(QStringLiteral("albumName"), name);
        m.insert(QStringLiteral("albumUri"), show.value(QStringLiteral("uri")).toString());
        m.insert(QStringLiteral("coverUrl"), pickImage(images, 64));
        m.insert(QStringLiteral("coverUrlLarge"), pickImage(images, 300));
    }
    m.insert(QStringLiteral("artistList"), artistList);
    return m;
}

} // namespace

Player::Player(SpotifyApi *api, LibrespotProcess *librespot, AuthManager *auth, QObject *parent)
    : QObject(parent), m_api(api), m_librespot(librespot), m_auth(auth)
{
    m_volume = QSettings().value(QStringLiteral("player/volume"), 60).toInt();

    m_pollTimer.setSingleShot(true);
    connect(&m_pollTimer, &QTimer::timeout, this, &Player::refresh);

    // Só redesenha a barra de progresso enquanto toca.
    m_tickTimer.setInterval(500);
    connect(&m_tickTimer, &QTimer::timeout, this, [this] {
        emit positionChanged();
        if (m_durationMs > 0 && positionMs() >= m_durationMs)
            refreshSoon(300);
    });

    // Volume: só manda para a API quando o usuário para de arrastar.
    m_volumeTimer.setSingleShot(true);
    m_volumeTimer.setInterval(250);
    connect(&m_volumeTimer, &QTimer::timeout, this, [this] {
        if (m_pendingVolume < 0)
            return;
        QVariantMap q { { QStringLiteral("volume_percent"), m_pendingVolume } };
        if (!m_activeDeviceId.isEmpty())
            q.insert(QStringLiteral("device_id"), m_activeDeviceId);
        m_api->put(QStringLiteral("/me/player/volume"), q, {});
        QSettings().setValue(QStringLiteral("player/volume"), m_pendingVolume);
        m_pendingVolume = -1;
    });

    connect(m_librespot, &LibrespotProcess::playbackEvent, this, [this] { refreshSoon(250); });
    connect(m_librespot, &LibrespotProcess::sessionLost, this, &Player::rememberForResume);
    connect(m_librespot, &LibrespotProcess::stateChanged, this, [this] {
        if (m_librespot->state() == LibrespotProcess::Ready)
            findLocalDevice(8);
        else if (!m_localDeviceId.isEmpty() && m_librespot->state() != LibrespotProcess::NeedsLogin) {
            m_localDeviceId.clear();
            emit localDeviceChanged();
            emit stateChanged();
        }
    });
    connect(m_auth, &AuthManager::authenticatedChanged, this, [this] {
        if (m_auth->isAuthenticated()) {
            refresh();
            if (m_librespot->state() == LibrespotProcess::Ready)
                findLocalDevice(8);
        } else {
            m_pollTimer.stop();
            clearState();
        }
    });

    if (m_auth->isAuthenticated())
        QTimer::singleShot(0, this, &Player::refresh);
}

QString Player::artistsText() const
{
    QStringList names;
    for (const QVariant &a : m_artists)
        names << a.toMap().value(QStringLiteral("name")).toString();
    return names.join(QStringLiteral(", "));
}

int Player::positionMs() const
{
    if (!m_isPlaying || !m_positionClock.isValid())
        return m_positionBase;
    const qint64 pos = m_positionBase + m_positionClock.elapsed();
    return int(m_durationMs > 0 ? qMin<qint64>(pos, m_durationMs) : pos);
}

void Player::setPositionBase(int ms)
{
    m_positionBase = ms;
    m_positionClock.restart();
    emit positionChanged();
}

// ---------------------------------------------------------------- estado

void Player::refresh()
{
    if (!m_auth->isAuthenticated() || m_requestInFlight)
        return;
    m_requestInFlight = true;
    m_api->get(QStringLiteral("/me/player"), { { QStringLiteral("additional_types"), QStringLiteral("episode") } },
               [this](int status, const QJsonDocument &doc) {
        m_requestInFlight = false;
        bool stale = false;
        if (status == 200 && doc.isObject())
            stale = !applyState(doc.object());
        else if (status == 204 && !(stale = !m_staleUris.isEmpty() && !m_staleDeadline.hasExpired()))
            clearState(); // nada tocando em nenhum dispositivo
        if (stale) { // o Spotify ainda não registrou a troca de faixa
            m_pollTimer.start(400);
            return;
        }
        scheduleNextPoll();
    });
}

void Player::scheduleNextPoll()
{
    int interval = m_isPlaying ? 5000 : 15000;
    if (m_isPlaying && m_durationMs > 0) {
        const int remaining = m_durationMs - positionMs();
        if (remaining > 0 && remaining < interval)
            interval = remaining + 600; // pega a troca de faixa na hora
    }
    m_pollTimer.start(interval);
}

void Player::refreshSoon(int ms)
{
    if (!m_pollTimer.isActive() || m_pollTimer.remainingTime() > ms)
        m_pollTimer.start(ms);
}

void Player::showTrack(const QVariantMap &track)
{
    m_trackUri = track.value(QStringLiteral("uri")).toString();
    m_trackName = track.value(QStringLiteral("name")).toString();
    m_durationMs = track.value(QStringLiteral("durationMs")).toInt();
    m_artists = track.value(QStringLiteral("artistList")).toList();
    m_albumName = track.value(QStringLiteral("albumName")).toString();
    m_albumUri = track.value(QStringLiteral("albumUri")).toString();
    m_coverUrl = track.value(QStringLiteral("coverUrl")).toString();
    m_coverUrlLarge = track.value(QStringLiteral("coverUrlLarge")).toString();
    emit trackChanged();
}

// Mostra já a faixa que o comando vai tocar; o próximo refresh() confirma ou corrige.
void Player::expectTrack(const QVariantMap &track)
{
    const QString uri = track.value(QStringLiteral("uri")).toString();
    if (uri != m_trackUri) {
        if (m_staleDeadline.hasExpired())
            m_staleUris.clear();
        m_staleUris.removeAll(uri);
        if (!m_trackUri.isEmpty())
            m_staleUris << m_trackUri;
        m_staleDeadline.setRemainingTime(4000);
        m_unconfirmed = true;
        showTrack(track);
        if (m_liked) { // ainda não sabemos se esta está nas curtidas
            m_liked = false;
            emit likedChanged();
        }
    }
    m_isPlaying = true;
    m_tickTimer.start();
    setPositionBase(0);
    emit stateChanged();
}

void Player::previewTrack(const QVariantMap &track, const QString &contextUri)
{
    // Sem dispositivo o comando pode falhar: aí quem muda a tela é a resposta do Spotify.
    if (track.value(QStringLiteral("uri")).toString().isEmpty() || targetDeviceForPlay().isEmpty())
        return;
    const QString albumId = track.value(QStringLiteral("albumId")).toString();
    const QString cover = track.value(QStringLiteral("coverUrl")).toString();
    m_contextUri = contextUri;
    ++m_queueSerial;
    expectTrack({
        { QStringLiteral("uri"), track.value(QStringLiteral("uri")) },
        { QStringLiteral("name"), track.value(QStringLiteral("name")) },
        { QStringLiteral("durationMs"), track.value(QStringLiteral("durationMs")) },
        { QStringLiteral("artistList"), track.value(QStringLiteral("artists")) },
        { QStringLiteral("albumName"), track.value(QStringLiteral("album")) },
        { QStringLiteral("albumUri"), albumId.isEmpty() ? QString() : QStringLiteral("spotify:album:") + albumId },
        { QStringLiteral("coverUrl"), cover },
        { QStringLiteral("coverUrlLarge"), cover }, // a grande vem com a confirmação
    });
}

// false = resposta atrasada, ainda com a faixa de antes do último comando (nada foi aplicado).
bool Player::applyState(const QJsonObject &obj)
{
    const QJsonObject item = obj.value(QStringLiteral("item")).toObject();
    const QString uri = item.value(QStringLiteral("uri")).toString();

    if (uri != m_trackUri && m_staleUris.contains(uri) && !m_staleDeadline.hasExpired())
        return false;
    m_staleUris.clear();

    if (uri != m_trackUri || m_unconfirmed) {
        m_unconfirmed = false;
        showTrack(simplifyItem(item));
        checkLiked();
        refreshQueue();
    }

    const QJsonObject device = obj.value(QStringLiteral("device")).toObject();
    const QJsonObject context = obj.value(QStringLiteral("context")).toObject();
    m_isPlaying = obj.value(QStringLiteral("is_playing")).toBool();
    m_shuffle = obj.value(QStringLiteral("shuffle_state")).toBool();
    m_repeatMode = obj.value(QStringLiteral("repeat_state")).toString(QStringLiteral("off"));
    m_contextUri = context.value(QStringLiteral("uri")).toString();
    m_activeDeviceId = device.value(QStringLiteral("id")).toString();
    m_activeDeviceName = device.value(QStringLiteral("name")).toString();
    emit stateChanged();

    if (device.contains(QStringLiteral("volume_percent")) && !device.value(QStringLiteral("volume_percent")).isNull()
        && m_pendingVolume < 0) {
        const int v = device.value(QStringLiteral("volume_percent")).toInt();
        if (v != m_volume) {
            m_volume = v;
            emit volumeChanged();
        }
    }

    setPositionBase(obj.value(QStringLiteral("progress_ms")).toInt());
    if (m_isPlaying)
        m_tickTimer.start();
    else
        m_tickTimer.stop();
    return true;
}

void Player::clearState()
{
    const bool hadTrack = hasTrack();
    m_isPlaying = false;
    m_tickTimer.stop();
    m_activeDeviceId.clear();
    m_activeDeviceName.clear();
    emit stateChanged();
    if (hadTrack && !m_auth->isAuthenticated()) {
        m_trackUri.clear();
        m_trackName.clear();
        m_artists.clear();
        m_coverUrl.clear();
        m_coverUrlLarge.clear();
        m_durationMs = 0;
        emit trackChanged();
    }
}

void Player::checkLiked()
{
    if (!m_trackUri.startsWith(QLatin1String("spotify:track:"))) {
        if (m_liked) {
            m_liked = false;
            emit likedChanged();
        }
        return;
    }
    const QString uri = m_trackUri;
    m_api->get(QStringLiteral("/me/library/contains"), { { QStringLiteral("uris"), uri } },
               [this, uri](int status, const QJsonDocument &doc) {
        if (status != 200 || uri != m_trackUri)
            return;
        const bool liked = doc.isArray() && doc.array().at(0).toBool();
        if (liked != m_liked) {
            m_liked = liked;
            emit likedChanged();
        }
    });
}

void Player::refreshQueue()
{
    const int serial = ++m_queueSerial;
    m_api->get(QStringLiteral("/me/player/queue"), {}, [this, serial](int status, const QJsonDocument &doc) {
        if (status != 200 || serial != m_queueSerial)
            return;
        m_queue.clear();
        for (const QJsonValue &v : doc.object().value(QStringLiteral("queue")).toArray())
            m_queue << simplifyItem(v.toObject());
        emit queueChanged();
    });
}

void Player::refreshDevices()
{
    m_api->get(QStringLiteral("/me/player/devices"), {}, [this](int status, const QJsonDocument &doc) {
        if (status != 200)
            return;
        m_devices.clear();
        for (const QJsonValue &v : doc.object().value(QStringLiteral("devices")).toArray()) {
            const QJsonObject d = v.toObject();
            m_devices << QVariantMap {
                { QStringLiteral("id"), d.value(QStringLiteral("id")).toString() },
                { QStringLiteral("name"), d.value(QStringLiteral("name")).toString() },
                { QStringLiteral("type"), d.value(QStringLiteral("type")).toString() },
                { QStringLiteral("active"), d.value(QStringLiteral("is_active")).toBool() },
                { QStringLiteral("local"), d.value(QStringLiteral("name")).toString() == m_librespot->deviceName() },
            };
        }
        emit devicesChanged();
    });
}

void Player::findLocalDevice(int attemptsLeft)
{
    if (!m_auth->isAuthenticated() || attemptsLeft <= 0)
        return;
    // O dispositivo do librespot demora alguns segundos para aparecer na API.
    m_api->get(QStringLiteral("/me/player/devices"), {}, [this, attemptsLeft](int status, const QJsonDocument &doc) {
        if (status == 200) {
            for (const QJsonValue &v : doc.object().value(QStringLiteral("devices")).toArray()) {
                const QJsonObject d = v.toObject();
                if (d.value(QStringLiteral("name")).toString() == m_librespot->deviceName()) {
                    const QString id = d.value(QStringLiteral("id")).toString();
                    if (id != m_localDeviceId) {
                        m_localDeviceId = id;
                        emit localDeviceChanged();
                        emit stateChanged();
                    }
                    if (!m_resumeBody.isEmpty())
                        resumeAfterEngineRestart();
                    return;
                }
            }
        }
        QTimer::singleShot(1500, this, [this, attemptsLeft] { findLocalDevice(attemptsLeft - 1); });
    });
}

// ---------------------------------------------------------------- queda do motor

// Quando a sessão do librespot cai, o Spotify perde a reprodução deste dispositivo e o motor
// novo sobe parado. Guardamos onde estava para retomar assim que o dispositivo reaparecer.
void Player::rememberForResume()
{
    if (!m_isPlaying || !playingHere() || m_trackUri.isEmpty())
        return;
    QJsonObject body { { QStringLiteral("position_ms"), positionMs() } };
    const QJsonObject offset { { QStringLiteral("uri"), m_trackUri } };
    if (!m_contextUri.isEmpty()) {
        body.insert(QStringLiteral("context_uri"), m_contextUri);
        body.insert(QStringLiteral("offset"), offset);
    } else if (m_lastUris.contains(m_trackUri)) {
        // Lista solta (busca, populares): manda a lista toda para manter o que vem depois.
        // Com "uris" usamos offset por posição, o mesmo formato do playUris.
        body.insert(QStringLiteral("uris"), QJsonArray::fromStringList(m_lastUris));
        body.insert(QStringLiteral("offset"),
                    QJsonObject { { QStringLiteral("position"), int(m_lastUris.indexOf(m_trackUri)) } });
    } else {
        body.insert(QStringLiteral("uris"), QJsonArray { m_trackUri });
    }
    m_resumeBody = body;
    m_resumeShuffle = m_shuffle;
    m_resumeRepeat = m_repeatMode;
}

void Player::resumeAfterEngineRestart()
{
    const QJsonObject body = std::exchange(m_resumeBody, {});
    const bool shuffle = m_resumeShuffle;
    const QString repeat = m_resumeRepeat;
    m_api->put(QStringLiteral("/me/player/play"), { { QStringLiteral("device_id"), m_localDeviceId } },
               QJsonDocument(body), [this, shuffle, repeat](int status, const QJsonDocument &) {
        if (status < 300) {
            // O motor novo começa com aleatório e repetição desligados.
            if (shuffle)
                m_api->put(QStringLiteral("/me/player/shuffle"), { { QStringLiteral("state"), true } }, {});
            if (repeat != QLatin1String("off"))
                m_api->put(QStringLiteral("/me/player/repeat"), { { QStringLiteral("state"), repeat } }, {});
        }
        refreshSoon(500);
    });
}

// ---------------------------------------------------------------- comandos

QString Player::targetDeviceForPlay() const
{
    // Igual ao app oficial: se algo já está ativo (celular, outro PC), toca lá.
    // Se nada está ativo, toca aqui no librespot.
    if (!m_activeDeviceId.isEmpty())
        return m_activeDeviceId;
    return m_localDeviceId;
}

void Player::sendPlay(const QJsonObject &body, const QString &deviceId, bool retried)
{
    QVariantMap q;
    if (!deviceId.isEmpty())
        q.insert(QStringLiteral("device_id"), deviceId);
    m_api->put(QStringLiteral("/me/player/play"), q, body.isEmpty() ? QJsonDocument() : QJsonDocument(body),
               [this, body, retried](int status, const QJsonDocument &) {
        if (status == 404 && !retried && !m_localDeviceId.isEmpty()) {
            // NO_ACTIVE_DEVICE: o dispositivo ativo sumiu, toca aqui.
            sendPlay(body, m_localDeviceId, true);
            return;
        }
        if (status >= 300)
            m_staleUris.clear(); // não trocou: o refresh volta a mostrar o que está tocando
        if (status == 404)
            emit message(tr("Nenhum dispositivo disponível. O motor de áudio está rodando?"));
        else if (status == 403)
            emit message(tr("O Spotify recusou o comando (precisa de Premium)."));
        refreshSoon(500);
    });
}

void Player::togglePlay()
{
    if (m_isPlaying) {
        m_resumeBody = {}; // pausou durante a reconexão do motor: não retoma sozinho
        m_isPlaying = false; // otimista
        m_tickTimer.stop();
        setPositionBase(positionMs());
        emit stateChanged();
        m_api->put(QStringLiteral("/me/player/pause"), {}, {}, [this](int, const QJsonDocument &) { refreshSoon(500); });
        return;
    }

    if (!m_resumeBody.isEmpty() && !m_localDeviceId.isEmpty()) {
        // O motor caiu tocando e já voltou: o Spotify perdeu o estado, então tocamos o que foi guardado.
        resumeAfterEngineRestart();
        return;
    }
    if (m_activeDeviceId.isEmpty() && !m_localDeviceId.isEmpty()) {
        // Nada ativo: transfere a sessão para cá e retoma de onde parou.
        transferTo(m_localDeviceId);
        return;
    }
    m_isPlaying = true;
    m_positionClock.restart();
    m_tickTimer.start();
    emit stateChanged();
    sendPlay({}, targetDeviceForPlay());
}

void Player::next()
{
    // A próxima já está na fila: mostra na hora. Repetindo a faixa, a fila não diz o que vem.
    if (!m_queue.isEmpty() && !m_activeDeviceId.isEmpty() && m_repeatMode != QLatin1String("track")) {
        const QVariantMap track = m_queue.takeFirst().toMap();
        ++m_queueSerial; // uma resposta a caminho ainda traria a fila de antes
        emit queueChanged();
        expectTrack(track);
    }
    m_api->post(QStringLiteral("/me/player/next"), {}, {}, [this](int status, const QJsonDocument &) {
        if (status >= 300)
            m_staleUris.clear();
        refreshSoon(400);
    });
}

void Player::previous()
{
    // Igual ao app oficial: depois de 3 s volta ao início da faixa.
    if (positionMs() > 3000) {
        seek(0);
        return;
    }
    m_api->post(QStringLiteral("/me/player/previous"), {}, {}, [this](int, const QJsonDocument &) { refreshSoon(400); });
}

void Player::seek(int ms)
{
    ms = qBound(0, ms, qMax(0, m_durationMs));
    setPositionBase(ms);
    m_api->put(QStringLiteral("/me/player/seek"), { { QStringLiteral("position_ms"), ms } }, {},
               [this](int, const QJsonDocument &) { refreshSoon(800); });
}

void Player::setVolume(int percent)
{
    percent = qBound(0, percent, 100);
    if (percent == m_volume)
        return;
    m_volume = percent;
    m_pendingVolume = percent;
    emit volumeChanged();
    m_volumeTimer.start();
}

void Player::toggleShuffle()
{
    m_shuffle = !m_shuffle;
    emit stateChanged();
    m_api->put(QStringLiteral("/me/player/shuffle"), { { QStringLiteral("state"), m_shuffle } }, {},
               [this](int, const QJsonDocument &) { refreshSoon(600); refreshQueue(); });
}

void Player::cycleRepeat()
{
    if (m_repeatMode == QLatin1String("off"))
        m_repeatMode = QStringLiteral("context");
    else if (m_repeatMode == QLatin1String("context"))
        m_repeatMode = QStringLiteral("track");
    else
        m_repeatMode = QStringLiteral("off");
    emit stateChanged();
    m_api->put(QStringLiteral("/me/player/repeat"), { { QStringLiteral("state"), m_repeatMode } }, {},
               [this](int, const QJsonDocument &) { refreshSoon(600); });
}

void Player::toggleLike()
{
    if (!m_trackUri.startsWith(QLatin1String("spotify:track:")))
        return;
    const bool newState = !m_liked;
    m_liked = newState;
    emit likedChanged();
    const QVariantMap q { { QStringLiteral("uris"), m_trackUri } };
    auto done = [this, newState](int status, const QJsonDocument &) {
        if (status >= 300) { // desfaz o otimismo
            m_liked = !newState;
            emit likedChanged();
            emit message(tr("Não consegui atualizar suas Músicas Curtidas."));
        } else {
            emit message(newState ? tr("Adicionada às Músicas Curtidas") : tr("Removida das Músicas Curtidas"));
        }
    };
    if (newState)
        m_api->put(QStringLiteral("/me/library"), q, {}, done);
    else
        m_api->del(QStringLiteral("/me/library"), q, {}, done);
}

void Player::playContext(const QString &contextUri, const QString &offsetUri, int offsetIndex,
                         const QVariantMap &track)
{
    m_resumeBody = {};
    m_lastUris.clear();
    QJsonObject body { { QStringLiteral("context_uri"), contextUri } };
    if (!offsetUri.isEmpty())
        body.insert(QStringLiteral("offset"), QJsonObject { { QStringLiteral("uri"), offsetUri } });
    else if (offsetIndex >= 0)
        body.insert(QStringLiteral("offset"), QJsonObject { { QStringLiteral("position"), offsetIndex } });
    previewTrack(track, contextUri);
    sendPlay(body, targetDeviceForPlay());
}

void Player::playUris(const QStringList &uris, int offsetIndex, const QVariantMap &track)
{
    m_resumeBody = {};
    if (uris.isEmpty())
        return;
    // A API aceita no máximo algumas centenas de URIs; mandamos uma janela em volta da faixa escolhida.
    const int start = qMax(0, offsetIndex - 50);
    const QStringList window = uris.mid(start, 300);
    m_lastUris = window;
    QJsonObject body {
        { QStringLiteral("uris"), QJsonArray::fromStringList(window) },
        { QStringLiteral("offset"), QJsonObject { { QStringLiteral("position"), offsetIndex - start } } },
    };
    previewTrack(track, {});
    sendPlay(body, targetDeviceForPlay());
}

void Player::addToQueue(const QString &uri)
{
    m_api->post(QStringLiteral("/me/player/queue"), { { QStringLiteral("uri"), uri } }, {},
                [this](int status, const QJsonDocument &) {
        emit message(status < 300 ? tr("Adicionada à fila") : tr("Não consegui adicionar à fila"));
        refreshQueue();
    });
}

void Player::transferTo(const QString &deviceId)
{
    m_resumeBody = {};
    if (deviceId.isEmpty())
        return;
    const QJsonObject body {
        { QStringLiteral("device_ids"), QJsonArray { deviceId } },
        { QStringLiteral("play"), true },
    };
    m_api->put(QStringLiteral("/me/player"), {}, QJsonDocument(body), [this](int status, const QJsonDocument &) {
        if (status >= 300)
            emit message(tr("Não consegui trocar de dispositivo."));
        refreshSoon(700);
        QTimer::singleShot(1500, this, &Player::refreshDevices);
    });
}

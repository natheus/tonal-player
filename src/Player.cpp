#include "Player.h"

#include "AuthManager.h"
#include "LibrespotProcess.h"
#include "SpotifyApi.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSettings>

#include <climits>
#include <utility>

namespace {

constexpr int kPauseSettleMs = 1000;
const QString kLastSession = QStringLiteral("player/lastSession");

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

    m_playDelay.setSingleShot(true);
    connect(&m_playDelay, &QTimer::timeout, this, [this] { sendPlay({}, targetDeviceForPlay()); });

    // Preciso: o padrão do Qt erra até 5%, o que passaria do fim da música.
    m_sleepTimer.setSingleShot(true);
    m_sleepTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_sleepTimer, &QTimer::timeout, this, [this] {
        const bool wasPlaying = m_isPlaying;
        setSleepTimer(0);
        if (wasPlaying)
            pauseForSleep(4);
    });

    connect(m_librespot, &LibrespotProcess::playbackEvent, this, [this] {
        m_engineActive = true;
        refreshSoon(250);
    });
    connect(m_librespot, &LibrespotProcess::sessionLost, this, &Player::rememberForResume);
    connect(m_librespot, &LibrespotProcess::stateChanged, this, [this] {
        if (m_librespot->state() == LibrespotProcess::Ready)
            findLocalDevice(8);
        else
            m_engineActive = m_playSentHere = false;
        if (m_librespot->state() != LibrespotProcess::Ready && !m_localDeviceId.isEmpty()
            && m_librespot->state() != LibrespotProcess::NeedsLogin) {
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
            m_resumeBody = {};
            setSleepTimer(0);
            QSettings().remove(kLastSession); // é da conta que saiu
            clearState();
        }
    });

    if (m_auth->isAuthenticated()) {
        loadSession();
        QTimer::singleShot(0, this, &Player::refresh);
    }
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
    updateSleepAtTrackEnd();
    emit positionChanged();
}

// ---------------------------------------------------------------- estado

void Player::refresh()
{
    if (!m_auth->isAuthenticated() || m_requestInFlight)
        return;
    m_requestInFlight = true;
    const int serial = m_playSerial;
    m_api->get(QStringLiteral("/me/player"), { { QStringLiteral("additional_types"), QStringLiteral("episode") } },
               [this, serial](int status, const QJsonDocument &doc) {
        m_requestInFlight = false;
        // O Spotify ainda diz "pausado", e o play já foi pedido.
        bool stale = m_playDelay.isActive() || serial != m_playSerial;
        if (stale) {
        } else if (status == 200 && doc.isObject())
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
    if (keepPendingResume(obj))
        return true;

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
                    if (!m_resumeBody.isEmpty() && m_resumeAuto)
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
    m_playDelay.stop();
    if (!playingHere() || m_trackUri.isEmpty())
        return;
    if (!m_isPlaying && !m_resumeBody.isEmpty())
        return; // parado, à espera do play: o que está guardado continua valendo
    m_resumeBody = resumeBody();
    m_resumeAuto = m_isPlaying; // pausado, espera a pessoa dar play
    m_resumeShuffle = m_shuffle;
    m_resumeRepeat = m_repeatMode;
}

// Corpo do play que recomeça a faixa atual neste ponto, dentro da playlist ou lista em que ela está.
QJsonObject Player::resumeBody() const
{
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
    return body;
}

void Player::saveSession(bool resumeNow)
{
    QSettings settings;
    const bool elsewhere = !m_activeDeviceId.isEmpty() && !playingHere();
    if (!m_auth->isAuthenticated() || !hasTrack() || (elsewhere && m_resumeBody.isEmpty())) {
        settings.remove(kLastSession);
        return;
    }
    const bool pending = !m_resumeBody.isEmpty();
    QJsonObject body = pending ? m_resumeBody : resumeBody();
    body.insert(QStringLiteral("position_ms"), positionMs());
    const QJsonObject session {
        { QStringLiteral("body"), body },
        { QStringLiteral("shuffle"), m_shuffle },
        { QStringLiteral("repeat"), m_repeatMode },
        { QStringLiteral("resumeNow"), resumeNow && (m_isPlaying || (pending && m_resumeAuto)) },
        { QStringLiteral("savedAt"), QDateTime::currentSecsSinceEpoch() },
        { QStringLiteral("track"), QJsonObject {
            { QStringLiteral("uri"), m_trackUri },
            { QStringLiteral("name"), m_trackName },
            { QStringLiteral("durationMs"), m_durationMs },
            { QStringLiteral("artistList"), QJsonArray::fromVariantList(m_artists) },
            { QStringLiteral("albumName"), m_albumName },
            { QStringLiteral("albumUri"), m_albumUri },
            { QStringLiteral("coverUrl"), m_coverUrl },
            { QStringLiteral("coverUrlLarge"), m_coverUrlLarge },
        } },
    };
    settings.setValue(kLastSession, QString::fromUtf8(QJsonDocument(session).toJson(QJsonDocument::Compact)));
}

// O motor novo herda do Spotify a faixa, mas não a playlist. Mostramos a última faixa parada e, no play,
// mandamos tocar a playlist a partir dela.
void Player::loadSession()
{
    const QJsonObject session =
        QJsonDocument::fromJson(QSettings().value(kLastSession).toString().toUtf8()).object();
    const QJsonObject body = session.value(QStringLiteral("body")).toObject();
    const QVariantMap track = session.value(QStringLiteral("track")).toObject().toVariantMap();
    if (body.isEmpty() || track.value(QStringLiteral("uri")).toString().isEmpty())
        return;
    const qint64 age = QDateTime::currentSecsSinceEpoch() - session.value(QStringLiteral("savedAt")).toInteger();
    m_resumeBody = body;
    m_resumeAuto = session.value(QStringLiteral("resumeNow")).toBool() && age >= 0 && age < 60;
    m_shuffle = m_resumeShuffle = session.value(QStringLiteral("shuffle")).toBool();
    m_repeatMode = m_resumeRepeat = session.value(QStringLiteral("repeat")).toString(QStringLiteral("off"));
    m_contextUri = body.value(QStringLiteral("context_uri")).toString();
    for (const QJsonValue &uri : body.value(QStringLiteral("uris")).toArray())
        m_lastUris << uri.toString();
    m_unconfirmed = true; // ao tocar, a resposta do Spotify completa o resto (curtida, fila)
    showTrack(track);
    setPositionBase(body.value(QStringLiteral("position_ms")).toInt());
    checkLiked();
}

// Há algo guardado para retomar: decide se a resposta do Spotify muda isso.
// true = continua valendo o que está guardado e na tela; false = aplicar a resposta.
bool Player::keepPendingResume(const QJsonObject &state)
{
    if (m_resumeBody.isEmpty())
        return false;
    const bool playing = state.value(QStringLiteral("is_playing")).toBool();
    const QString device = state.value(QStringLiteral("device")).toObject().value(QStringLiteral("name")).toString();
    if (!device.isEmpty() && device != m_librespot->deviceName()) {
        if (playing || !m_resumeAuto)
            m_resumeBody = {}; // a pessoa está ouvindo em outro aparelho
        return false;
    }
    if (m_resumeAuto)
        return false; // retoma assim que o dispositivo aparecer
    // Logo depois de abrir, a resposta ainda pode ser da execução anterior: só vale se o motor novo já agiu.
    if (!playing || m_localDeviceId.isEmpty() || !m_engineActive)
        return true;
    const QString uri = state.value(QStringLiteral("item")).toObject().value(QStringLiteral("uri")).toString();
    if (uri != m_trackUri) {
        m_resumeBody = {}; // mandaram tocar outra coisa aqui
        return false;
    }
    // O motor retomou a faixa sozinho, sem a playlist: devolve a playlist no ponto em que está.
    m_isPlaying = true;
    m_tickTimer.start();
    setPositionBase(state.value(QStringLiteral("progress_ms")).toInt());
    emit stateChanged();
    resumeAfterEngineRestart();
    return true;
}

void Player::resumeAfterEngineRestart()
{
    QJsonObject body = std::exchange(m_resumeBody, {});
    // Alguns contextos (artista) não aceitam começar numa faixa: nesse caso toca só a faixa.
    const QJsonObject trackOnly { { QStringLiteral("uris"), QJsonArray { m_trackUri } },
                                  { QStringLiteral("position_ms"), positionMs() } };
    if (!m_resumeAuto)
        body.insert(QStringLiteral("position_ms"), positionMs()); // a barra pode ter sido arrastada
    m_resumeAuto = false;
    const bool shuffle = m_resumeShuffle;
    const QString repeat = m_resumeRepeat;
    m_api->put(QStringLiteral("/me/player/play"), { { QStringLiteral("device_id"), m_localDeviceId } },
               QJsonDocument(body), [this, shuffle, repeat, body, trackOnly](int status, const QJsonDocument &) {
        if (status >= 400 && status < 500 && status != 401 && status != 429
            && body.contains(QStringLiteral("context_uri"))) {
            sendPlay(trackOnly, m_localDeviceId);
            return;
        }
        if (status >= 200 && status < 300) {
            m_playSentHere = true;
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
    ++m_playSerial;
    m_api->put(QStringLiteral("/me/player/play"), q, body.isEmpty() ? QJsonDocument() : QJsonDocument(body),
               [this, body, deviceId, retried](int status, const QJsonDocument &reply) {
        if (status == 404 && !retried && !m_localDeviceId.isEmpty()) {
            // NO_ACTIVE_DEVICE: o dispositivo ativo sumiu, toca aqui.
            sendPlay(body, m_localDeviceId, true);
            return;
        }
        ++m_playSerial;
        if (status >= 200 && status < 300 && !body.isEmpty() && !deviceId.isEmpty() && deviceId == m_localDeviceId)
            m_playSentHere = true;
        if (status >= 300)
            m_staleUris.clear(); // não trocou: o refresh volta a mostrar o que está tocando
        if (status == 404)
            emit message(tr("Nenhum dispositivo disponível. O motor de áudio está rodando?"));
        else if (status == 403) {
            // Conta sem Premium é só um dos motivos: "Restriction violated" é o aparelho recusando o comando.
            const QString reason = reply.object().value(QStringLiteral("error")).toObject()
                                       .value(QStringLiteral("reason")).toString();
            emit message(reason == QLatin1String("PREMIUM_REQUIRED")
                             ? tr("O Spotify recusou o comando (precisa de Premium).")
                             : tr("O aparelho não conseguiu tocar isso. Tente de novo ou escolha outra música."));
        }
        refreshSoon(500);
    });
}

void Player::togglePlay()
{
    if (m_isPlaying) {
        m_resumeBody = {}; // pausou durante a reconexão do motor: não retoma sozinho
        const int position = positionMs();
        m_isPlaying = false; // otimista
        m_tickTimer.stop();
        setPositionBase(position);
        emit stateChanged();
        if (m_playDelay.isActive()) { // o play ainda não tinha saído: continua pausado
            m_playDelay.stop();
            return;
        }
        m_pauseInFlight = true;
        m_api->put(QStringLiteral("/me/player/pause"), {}, {}, [this](int, const QJsonDocument &) {
            m_pauseInFlight = false;
            m_pauseSettles.setRemainingTime(kPauseSettleMs);
            if (m_playDelay.isActive())
                m_playDelay.start(kPauseSettleMs);
            refreshSoon(500);
        });
        return;
    }

    // Um motor que acabou de subir assume a última faixa do Spotify sem a playlist, e aí um play sem corpo não toca
    // nada. O primeiro play daqui vai sempre completo.
    const bool here = m_activeDeviceId.isEmpty() || m_activeDeviceName == m_librespot->deviceName();
    if (m_resumeBody.isEmpty() && here && !m_playSentHere && hasTrack())
        m_resumeBody = resumeBody();

    if (!m_resumeBody.isEmpty()) {
        // O motor caiu ou o Tonal reabriu: o Spotify perdeu a playlist, então tocamos o que foi guardado.
        m_resumeShuffle = m_shuffle;
        m_resumeRepeat = m_repeatMode;
        if (!m_localDeviceId.isEmpty()) {
            m_isPlaying = true;
            m_tickTimer.start();
            setPositionBase(positionMs());
            emit stateChanged();
            resumeAfterEngineRestart();
            return;
        }
        const auto engine = m_librespot->state();
        if (engine == LibrespotProcess::Starting || engine == LibrespotProcess::Ready) {
            m_resumeBody.insert(QStringLiteral("position_ms"), positionMs());
            m_resumeAuto = true; // o findLocalDevice toca quando o dispositivo aparecer
            emit message(tr("O motor de áudio está iniciando. A música já vai tocar."));
            if (engine == LibrespotProcess::Ready)
                findLocalDevice(4);
            return;
        }
    }
    if (m_activeDeviceId.isEmpty() && !m_localDeviceId.isEmpty()) {
        // Nada ativo: transfere a sessão para cá e retoma de onde parou.
        transferTo(m_localDeviceId);
        return;
    }
    m_isPlaying = true;
    setPositionBase(m_positionBase);
    m_tickTimer.start();
    emit stateChanged();
    // Se o play chega antes de o librespot avisar que pausou, ele toca mas fica marcado como pausado para sempre.
    if (playingHere() && (m_pauseInFlight || !m_pauseSettles.hasExpired())) {
        m_playDelay.start(m_pauseInFlight ? 5000 : int(m_pauseSettles.remainingTime()));
        return;
    }
    sendPlay({}, targetDeviceForPlay());
}

// ---------------------------------------------------------------- timer para dormir

void Player::setSleepTimer(int mode)
{
    m_sleepTimer.stop();
    if (mode > 0)
        m_sleepTimer.start(mode * 60 * 1000);
    if (mode != m_sleepMode) {
        m_sleepMode = mode;
        emit sleepTimerChanged();
    }
    updateSleepAtTrackEnd();
}

int Player::sleepMinutesLeft() const
{
    return m_sleepMode > 0 ? (m_sleepTimer.remainingTime() + 59999) / 60000 : 0;
}

// Chamado sempre que a faixa, a posição ou o play/pause mudam.
void Player::updateSleepAtTrackEnd()
{
    if (m_sleepMode != SleepAtTrackEnd)
        return;
    // Pausa 1 s antes do fim: o comando leva um instante e a próxima faixa não chega a começar.
    if (m_isPlaying && m_durationMs > 0)
        m_sleepTimer.start(qMax(0, m_durationMs - positionMs() - 1000));
    else
        m_sleepTimer.stop();
}

// Insiste em caso de falha: quem ligou o timer pode já estar dormindo.
void Player::pauseForSleep(int attemptsLeft)
{
    m_playDelay.stop();
    m_api->put(QStringLiteral("/me/player/pause"), {}, {}, [this, attemptsLeft](int status, const QJsonDocument &) {
        const bool failed = status == 0 || status == 429 || status >= 500;
        if (failed && attemptsLeft > 1) {
            QTimer::singleShot(5000, this, [this, attemptsLeft] { pauseForSleep(attemptsLeft - 1); });
            return;
        }
        if (status >= 200 && status < 300)
            emit message(tr("Timer para dormir: música pausada"));
        refreshSoon(500);
    });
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
    m_playDelay.stop();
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
    m_playDelay.stop();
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
    m_playDelay.stop();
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

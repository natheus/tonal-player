#pragma once

#include <QDeadlineTimer>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QTimer>
#include <QVariantList>

class SpotifyApi;
class LibrespotProcess;
class AuthManager;

// Estado de reprodução + comandos (play, pause, próxima, seek, volume...).
// O estado vem de GET /me/player; a posição da barra é interpolada localmente
// para não precisar consultar a API a cada segundo.
class Player : public QObject
{
    Q_OBJECT
    Q_PROPERTY(bool hasTrack READ hasTrack NOTIFY trackChanged)
    Q_PROPERTY(QString trackName READ trackName NOTIFY trackChanged)
    Q_PROPERTY(QString trackUri READ trackUri NOTIFY trackChanged)
    Q_PROPERTY(QVariantList artists READ artists NOTIFY trackChanged)
    Q_PROPERTY(QString artistsText READ artistsText NOTIFY trackChanged)
    Q_PROPERTY(QString albumName READ albumName NOTIFY trackChanged)
    Q_PROPERTY(QString albumUri READ albumUri NOTIFY trackChanged)
    Q_PROPERTY(QString coverUrl READ coverUrl NOTIFY trackChanged)
    Q_PROPERTY(QString coverUrlLarge READ coverUrlLarge NOTIFY trackChanged)
    Q_PROPERTY(int durationMs READ durationMs NOTIFY trackChanged)
    Q_PROPERTY(QString contextUri READ contextUri NOTIFY stateChanged)
    Q_PROPERTY(bool isPlaying READ isPlaying NOTIFY stateChanged)
    Q_PROPERTY(bool shuffle READ shuffle NOTIFY stateChanged)
    Q_PROPERTY(QString repeatMode READ repeatMode NOTIFY stateChanged)
    Q_PROPERTY(int volume READ volume NOTIFY volumeChanged)
    Q_PROPERTY(int positionMs READ positionMs NOTIFY positionChanged)
    Q_PROPERTY(bool liked READ liked NOTIFY likedChanged)
    Q_PROPERTY(QString activeDeviceId READ activeDeviceId NOTIFY stateChanged)
    Q_PROPERTY(QString activeDeviceName READ activeDeviceName NOTIFY stateChanged)
    Q_PROPERTY(bool playingHere READ playingHere NOTIFY stateChanged)
    Q_PROPERTY(QString localDeviceId READ localDeviceId NOTIFY localDeviceChanged)
    Q_PROPERTY(QVariantList queue READ queue NOTIFY queueChanged)
    Q_PROPERTY(QVariantList devices READ devices NOTIFY devicesChanged)
    // Timer para dormir: 0 = desligado, SleepAtTrackEnd = no fim da música, ou os minutos escolhidos.
    Q_PROPERTY(int sleepTimer READ sleepTimer NOTIFY sleepTimerChanged)

public:
    Player(SpotifyApi *api, LibrespotProcess *librespot, AuthManager *auth, QObject *parent = nullptr);

    bool hasTrack() const { return !m_trackUri.isEmpty(); }
    QString trackName() const { return m_trackName; }
    QString trackUri() const { return m_trackUri; }
    QVariantList artists() const { return m_artists; }
    QString artistsText() const;
    QString albumName() const { return m_albumName; }
    QString albumUri() const { return m_albumUri; }
    QString coverUrl() const { return m_coverUrl; }
    QString coverUrlLarge() const { return m_coverUrlLarge; }
    int durationMs() const { return m_durationMs; }
    QString contextUri() const { return m_contextUri; }
    bool isPlaying() const { return m_isPlaying; }
    bool shuffle() const { return m_shuffle; }
    QString repeatMode() const { return m_repeatMode; }
    int volume() const { return m_volume; }
    int positionMs() const;
    bool liked() const { return m_liked; }
    QString activeDeviceId() const { return m_activeDeviceId; }
    QString activeDeviceName() const { return m_activeDeviceName; }
    bool playingHere() const { return !m_localDeviceId.isEmpty() && m_activeDeviceId == m_localDeviceId; }
    QString localDeviceId() const { return m_localDeviceId; }
    QVariantList queue() const { return m_queue; }
    QVariantList devices() const { return m_devices; }
    int sleepTimer() const { return m_sleepMode; }

    static constexpr int SleepAtTrackEnd = -1;
    Q_INVOKABLE void setSleepTimer(int mode);
    Q_INVOKABLE int sleepMinutesLeft() const;

    // Ao fechar o Tonal, guarda o que tocava aqui para a próxima abertura continuar com a playlist.
    // resumeNow: é um reinício pedido pelo app, então a música volta sozinha.
    void saveSession(bool resumeNow);

    Q_INVOKABLE void togglePlay();
    Q_INVOKABLE void next();
    Q_INVOKABLE void previous();
    Q_INVOKABLE void seek(int ms);
    Q_INVOKABLE void setVolume(int percent);
    Q_INVOKABLE void toggleShuffle();
    Q_INVOKABLE void cycleRepeat();
    Q_INVOKABLE void toggleLike();
    // Toca um álbum/playlist/artista. offsetUri ou offsetIndex escolhem a faixa inicial.
    // track (opcional) é a faixa clicada, para a tela mudar na hora, sem esperar o Spotify:
    // { uri, name, artists: [{id, name}], album, albumId, coverUrl, durationMs }.
    Q_INVOKABLE void playContext(const QString &contextUri, const QString &offsetUri = {}, int offsetIndex = -1,
                                 const QVariantMap &track = {});
    // Toca uma lista solta de faixas (ex.: resultados de busca).
    Q_INVOKABLE void playUris(const QStringList &uris, int offsetIndex = 0, const QVariantMap &track = {});
    Q_INVOKABLE void addToQueue(const QString &uri);
    Q_INVOKABLE void transferTo(const QString &deviceId);
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void refreshQueue();
    Q_INVOKABLE void refreshDevices();

signals:
    void trackChanged();
    void stateChanged();
    void volumeChanged();
    void positionChanged();
    void likedChanged();
    void localDeviceChanged();
    void queueChanged();
    void devicesChanged();
    void sleepTimerChanged();
    void message(const QString &text);

private:
    bool applyState(const QJsonObject &obj);
    void showTrack(const QVariantMap &track);
    void expectTrack(const QVariantMap &track);
    void previewTrack(const QVariantMap &track, const QString &contextUri);
    void clearState();
    void refreshSoon(int ms = 400);
    void scheduleNextPoll();
    void checkLiked();
    void findLocalDevice(int attemptsLeft);
    QString targetDeviceForPlay() const;
    void sendPlay(const QJsonObject &body, const QString &deviceId, bool retried = false);
    void setPositionBase(int ms);
    QJsonObject resumeBody() const;
    void rememberForResume();
    void resumeAfterEngineRestart();
    void loadSession();
    bool keepPendingResume(const QJsonObject &state);
    void updateSleepAtTrackEnd();
    void pauseForSleep(int attemptsLeft);

    SpotifyApi *m_api;
    LibrespotProcess *m_librespot;
    AuthManager *m_auth;

    QTimer m_pollTimer;
    QTimer m_tickTimer;
    QTimer m_volumeTimer;
    QElapsedTimer m_positionClock;
    int m_positionBase = 0;
    int m_pendingVolume = -1;
    bool m_requestInFlight = false;
    int m_playSerial = 0; // muda a cada play: descarta um /me/player pedido antes dele

    QString m_trackName, m_trackUri, m_albumName, m_albumUri, m_coverUrl, m_coverUrlLarge;
    QVariantList m_artists;
    int m_durationMs = 0;
    QString m_contextUri;
    bool m_isPlaying = false;
    bool m_shuffle = false;
    QString m_repeatMode = QStringLiteral("off");
    int m_volume = 60;
    bool m_liked = false;
    QString m_activeDeviceId, m_activeDeviceName, m_localDeviceId;
    QVariantList m_queue, m_devices;
    int m_queueSerial = 0;

    // Troca de faixa mostrada antes de o Spotify confirmar. Logo depois do comando, /me/player ainda pode
    // responder com uma das faixas anteriores: elas são ignoradas até o prazo.
    bool m_unconfirmed = false;
    QStringList m_staleUris;
    QDeadlineTimer m_staleDeadline;

    // Lista do último playUris (busca, populares): a retomada precisa dela para não perder a fila.
    QStringList m_lastUris;
    // O que retomar quando o motor voltar depois de perder a sessão (vazio = nada).
    QJsonObject m_resumeBody;
    bool m_resumeAuto = false;     // retoma sozinho; senão, só quando a pessoa der play
    bool m_playSentHere = false;   // este motor já recebeu um play completo (com playlist ou lista) do Tonal
    bool m_engineActive = false;   // o motor já tocou ou carregou algo desde que ficou pronto
    bool m_resumeShuffle = false;
    QString m_resumeRepeat;

    // Pausar e retomar em seguida confunde o librespot (ver togglePlay): o play espera a pausa assentar.
    QTimer m_playDelay;
    bool m_pauseInFlight = false;
    QDeadlineTimer m_pauseSettles;

    QTimer m_sleepTimer;
    int m_sleepMode = 0;
};

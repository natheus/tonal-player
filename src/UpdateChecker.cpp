#include "UpdateChecker.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSettings>
#include <QVersionNumber>

Q_LOGGING_CATEGORY(lcUpdate, "tonal.update", QtInfoMsg)

namespace {
const QString kLastCheck = QStringLiteral("updates/lastCheck"); // segundos desde 1970
const QString kLatest = QStringLiteral("updates/latest");
const QString kDismissed = QStringLiteral("updates/dismissed");
constexpr qint64 kDay = 24 * 3600;
} // namespace

UpdateChecker::UpdateChecker(QNetworkAccessManager *nam, QObject *parent)
    : QObject(parent), m_nam(nam)
{
    setLatest(QSettings().value(kLatest).toString()); // o que a última consulta achou

    // A primeira consulta espera o app abrir; depois, de hora em hora, vê se já passou um dia.
    connect(&m_timer, &QTimer::timeout, this, [this] {
        m_timer.start(3600 * 1000);
        checkIfDue();
    });
    m_timer.start(10 * 1000);
}

QString UpdateChecker::pageUrl() const
{
    return QStringLiteral("https://github.com/natheus/tonal-player/releases/latest");
}

bool UpdateChecker::dismissed() const
{
    return !m_newVersion.isEmpty() && QSettings().value(kDismissed).toString() == m_newVersion;
}

void UpdateChecker::dismiss()
{
    QSettings().setValue(kDismissed, m_newVersion);
    emit changed();
}

void UpdateChecker::setLatest(const QString &version)
{
    const QVersionNumber latest = QVersionNumber::fromString(version);
    const QVersionNumber current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
    const QString newer = latest > current ? latest.toString() : QString();
    if (newer == m_newVersion)
        return;
    m_newVersion = newer;
    emit changed();
}

void UpdateChecker::checkIfDue()
{
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const qint64 last = QSettings().value(kLastCheck).toLongLong();
    if (last <= now && now - last < kDay) // last > now: o relógio do computador voltou
        return;

    QNetworkRequest req(QUrl(QStringLiteral("https://api.github.com/repos/natheus/tonal-player/releases/latest")));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("Tonal/%1").arg(QCoreApplication::applicationVersion()));
    req.setTransferTimeout(15000);
    QNetworkReply *reply = m_nam->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, now] {
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        qCDebug(lcUpdate) << "última release ->" << status;
        if (status == 0)
            return; // sem internet: tenta de novo daqui a uma hora
        QSettings().setValue(kLastCheck, now);
        QString tag = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("tag_name")).toString();
        if (status != 200 || !tag.startsWith(QLatin1Char('v')))
            return;
        tag.remove(0, 1);
        QSettings().setValue(kLatest, tag);
        setLatest(tag);
    });
}

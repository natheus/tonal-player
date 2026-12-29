#pragma once

#include <QObject>
#include <QString>
#include <QTimer>

class QNetworkAccessManager;

// Aviso de versão nova: consulta a última release do Tonal no GitHub, no máximo uma vez por dia.
// Só avisa; quem baixa e instala é a pessoa, pela página da release. Falhas ficam só no log.
class UpdateChecker : public QObject
{
    Q_OBJECT
    // Versão mais nova que a instalada ("0.7.0"), ou vazio.
    Q_PROPERTY(QString newVersion READ newVersion NOTIFY changed)
    // A pessoa fechou o aviso desta versão: some da barra e continua no menu da conta.
    Q_PROPERTY(bool dismissed READ dismissed NOTIFY changed)
    Q_PROPERTY(QString pageUrl READ pageUrl CONSTANT)

public:
    explicit UpdateChecker(QNetworkAccessManager *nam, QObject *parent = nullptr);

    QString newVersion() const { return m_newVersion; }
    bool dismissed() const;
    QString pageUrl() const;

    Q_INVOKABLE void dismiss();

signals:
    void changed();

private:
    void checkIfDue();
    void setLatest(const QString &version);

    QNetworkAccessManager *m_nam;
    QTimer m_timer;
    QString m_newVersion;
};

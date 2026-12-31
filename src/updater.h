#pragma once

#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QUrl>

class QNetworkReply;

// Finds newer releases on GitHub, then downloads and verifies their installer.
class Updater : public QObject {
    Q_OBJECT

public:
    struct Release {
        QString version;
        QUrl pageUrl;
        QUrl installerUrl;
        QByteArray sha256; // lowercase hex
        bool isValid() const { return !version.isEmpty(); }
        bool isInstallable() const {
            return installerUrl.isValid() && sha256.size() == 64;
        }
    };

    explicit Updater(QObject *parent = nullptr);

    static QString currentVersion();
    static bool isNewer(const QString &candidate, const QString &current);

    // Returns an invalid release when the reply cannot be trusted or understood.
    static Release parseRelease(const QByteArray &json);

    // False for portable copies, which an MSI must not replace.
    static bool isInstalledCopy();

    // Runs the installer once this process has exited, then reopens the app.
    static bool launchInstaller(const QString &installerPath);

    void startAutomaticChecks();
    void check(bool requestedByUser);
    void download();
    const Release &available() const { return m_available; }

signals:
    void updateAvailable(const QString &version);
    void upToDate();
    void checkFailed(const QString &message);
    void downloadProgress(int percent);
    void downloadFailed(const QString &message);
    void readyToInstall(const QString &installerPath);

private:
    void finishDownload(QNetworkReply *reply);

    QNetworkAccessManager m_network;
    QTimer m_timer;
    QPointer<QNetworkReply> m_checkReply;
    QPointer<QNetworkReply> m_downloadReply;
    Release m_available;
    QFile m_file;
    QCryptographicHash m_hash{QCryptographicHash::Sha256};
};

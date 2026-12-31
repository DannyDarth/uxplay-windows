#include "updater.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QVersionNumber>

#include <chrono>

#ifdef _WIN32
#include <windows.h>
#include <string>
#endif

#ifndef UPDATE_API_BASE
#define UPDATE_API_BASE "https://api.github.com"
#endif
#ifndef UPDATE_DOWNLOAD_BASE
#define UPDATE_DOWNLOAD_BASE "https://github.com"
#endif

using namespace std::chrono_literals;

namespace {

QString installerAssetName() {
#ifdef Q_PROCESSOR_ARM_64
    return QStringLiteral("uxplay-windows-arm64.msi");
#else
    return QStringLiteral("uxplay-windows-x64.msi");
#endif
}

QString updateDirectory() {
    return QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)
        + "/updates";
}

QNetworkRequest makeRequest(const QUrl &url) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      "uxplay-windows/" + Updater::currentVersion());
    request.setTransferTimeout(30000); // gives up after 30 s without any data
    return request;
}

} // namespace

Updater::Updater(QObject *parent) : QObject(parent) {
    connect(&m_timer, &QTimer::timeout, this, [this]() { check(false); });
}

QString Updater::currentVersion() {
    return QStringLiteral(APP_VERSION);
}

bool Updater::isNewer(const QString &candidate, const QString &current) {
    const auto a = QVersionNumber::fromString(candidate);
    const auto b = QVersionNumber::fromString(current);
    return !a.isNull() && !b.isNull() && a.normalized() > b.normalized();
}

Updater::Release Updater::parseRelease(const QByteArray &json) {
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    QString version = root.value("tag_name").toString();
    if (version.startsWith('v')) version.remove(0, 1);

    qsizetype suffix = 0;
    if (QVersionNumber::fromString(version, &suffix).segmentCount() < 2
        || suffix != version.size()) {
        return {};
    }

    const QString repository =
        QStringLiteral(UPDATE_DOWNLOAD_BASE "/" UPDATE_REPOSITORY "/releases/");

    Release release;
    release.version = version;
    release.pageUrl = QUrl(repository + "tag/v" + version);

    for (const QJsonValue &value : root.value("assets").toArray()) {
        const QJsonObject asset = value.toObject();
        if (asset.value("name").toString() != installerAssetName()) continue;

        const QString url = asset.value("browser_download_url").toString();
        const QString digest = asset.value("digest").toString();
        if (url.startsWith(repository + "download/") && digest.startsWith("sha256:")) {
            release.installerUrl = QUrl(url);
            release.sha256 = digest.mid(7).toLower().toLatin1();
        }
        break;
    }
    return release;
}

void Updater::startAutomaticChecks() {
    // Remove the installer left over from a previous update.
    QDir(updateDirectory()).removeRecursively();

    QTimer::singleShot(5s, this, [this]() { check(false); });
    m_timer.start(6h);
}

void Updater::check(bool requestedByUser) {
    if (m_checkReply || m_downloadReply) return;

    QNetworkRequest request = makeRequest(QUrl(QStringLiteral(
        UPDATE_API_BASE "/repos/" UPDATE_REPOSITORY "/releases/latest")));
    request.setRawHeader("Accept", "application/vnd.github+json");

    QNetworkReply *reply = m_network.get(request);
    m_checkReply = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply, requestedByUser]() {
        reply->deleteLater();
        m_checkReply = nullptr;

        if (reply->error() != QNetworkReply::NoError) {
            qWarning().noquote() << "[updater] Check failed:" << reply->errorString();
            if (requestedByUser) emit checkFailed(reply->errorString());
            return;
        }

        const Release release = parseRelease(reply->readAll());
        if (!release.isValid()) {
            qWarning("[updater] Unexpected reply from the update server.");
            if (requestedByUser) emit checkFailed("Unexpected reply from GitHub.");
            return;
        }

        qInfo().noquote() << "[updater] Installed:" << currentVersion()
                          << "Latest:" << release.version;
        if (isNewer(release.version, currentVersion())) {
            m_available = release;
            emit updateAvailable(release.version);
        } else if (requestedByUser) {
            emit upToDate();
        }
    });
}

void Updater::download() {
    if (m_downloadReply || !m_available.isInstallable()) return;

    const QString directory = updateDirectory();
    m_file.setFileName(directory + "/uxplay-windows-" + m_available.version + ".msi");
    if (!QDir().mkpath(directory)
        || !m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        emit downloadFailed("Unable to save the update: " + m_file.errorString());
        return;
    }
    m_hash.reset();

    QNetworkReply *reply = m_network.get(makeRequest(m_available.installerUrl));
    m_downloadReply = reply;
    connect(reply, &QNetworkReply::readyRead, this, [this, reply]() {
        const QByteArray data = reply->readAll();
        m_hash.addData(data);
        if (m_file.write(data) != data.size()) reply->abort();
    });
    connect(reply, &QNetworkReply::downloadProgress, this,
            [this](qint64 received, qint64 total) {
        if (total > 0) emit downloadProgress(int(received * 100 / total));
    });
    connect(reply, &QNetworkReply::finished, this,
            [this, reply]() { finishDownload(reply); });
}

void Updater::finishDownload(QNetworkReply *reply) {
    reply->deleteLater();
    m_downloadReply = nullptr;

    QString error;
    const bool flushed = m_file.flush();
    if (m_file.error() != QFileDevice::NoError || !flushed) {
        error = "Unable to save the update: " + m_file.errorString();
    } else if (reply->error() != QNetworkReply::NoError) {
        error = "Download failed: " + reply->errorString();
    } else if (m_hash.result().toHex() != m_available.sha256) {
        error = "The downloaded update is damaged, so it was not installed.";
    }
    m_file.close();

    if (!error.isEmpty()) {
        m_file.remove();
        qWarning().noquote() << "[updater]" << error;
        emit downloadFailed(error);
        return;
    }

    qInfo("[updater] Update downloaded and verified.");
    emit readyToInstall(m_file.fileName());
}

bool Updater::isInstalledCopy() {
#ifdef _WIN32
    const QString application =
        QDir::cleanPath(QCoreApplication::applicationDirPath()) + '/';
    for (const char *variable : {"ProgramFiles", "ProgramW6432"}) {
        const QString root = qEnvironmentVariable(variable);
        if (!root.isEmpty()
            && application.startsWith(QDir::fromNativeSeparators(root) + '/',
                                      Qt::CaseInsensitive)) {
            return true;
        }
    }
#endif
    return false;
}

bool Updater::launchInstaller(const QString &installerPath) {
#ifdef _WIN32
    wchar_t systemDirectory[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return false;

    const QString system = QString::fromWCharArray(systemDirectory);
    const QString installer = QDir::toNativeSeparators(installerPath);
    const QString workingDirectory =
        QDir::toNativeSeparators(QFileInfo(installerPath).absolutePath());
    const QString directory =
        QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
    const QString application =
        QDir::toNativeSeparators(QCoreApplication::applicationFilePath());

    // cmd.exe outlives this process, waits for Windows Installer (which asks for
    // administrator rights by itself), and then reopens the app without them.
    // The app is reopened even if the update was cancelled or failed.
    const QString command = QStringLiteral(
        "\"%1\\cmd.exe\" /d /s /c \""
        "start \"\" /wait \"%1\\msiexec.exe\" /i \"%2\" INSTALLDIR=\"%3\""
        " MSIRESTARTMANAGERCONTROL=Disable /passive /norestart"
        " /l*v \"%4\\install.log\""
        " & start \"\" /d \"%3\" \"%5\"\"")
        .arg(system, installer, directory, workingDirectory, application);

    std::wstring commandLine = command.toStdWString();
    const std::wstring workingDirectoryW = workingDirectory.toStdWString();
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process = {};

    AllowSetForegroundWindow(ASFW_ANY);
    if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, workingDirectoryW.c_str(),
                        &startup, &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
#else
    Q_UNUSED(installerPath);
    return false;
#endif
}

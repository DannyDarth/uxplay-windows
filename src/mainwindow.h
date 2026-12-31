#pragma once

#include <string>

#include <QLabel>
#include <QMainWindow>
#include <QComboBox>
#include <QPushButton>
#include <QSystemTrayIcon>
#include <QProcess>
#include <QCheckBox>
#include <QMessageBox>
#include <QPointer>

class QMenu;
class QAction;
class AirPlayWorker;
class LogViewer;
class QFrame;
class Updater;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    static constexpr int RestartExitCode = 100;
    static constexpr int UpdateExitCode = 101;

    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void onTrayActivated(QSystemTrayIcon::ActivationReason reason);
    void toggleAutostart(bool checked);
    void showLicense();
    void openSettingsFile();
    void openListArgsFile();
    void openCurrentLog();
    void quit();
    void onAirplayStarted();
    void onAirplayStopped();
    void onAirplayError(const QString &message);
    void toggleBle(bool checked); // bluetooth
    void toggleForceFullscreen(bool checked);
    void onRendererChanged(int index);


private:
    void startServer();
    void stopServer();
    void setupTray();
    void setupUI();
    void setupUpdater();
    void installUpdate();
    void updateStatus();
    void startBluetoothBeacon(const QString &path);
    void stopBluetoothBeacon();
    void forwardBluetoothOutput(bool finished = false);
    void applyRendererAndFullscreenArgs(QStringList &args);
    void applyAudioArgs(QStringList &args);

    QProcess *m_beacon = nullptr;
    QByteArray m_beaconOutput;

    QStringList getArgumentsFromFile();
    void ensureSettingsFileExists();
    QString userArgumentsPath() const;
    QString machineArgumentsPath() const;
    QString activeArgumentsPath() const;
    QString expandEnvironmentVariables(const QString &content) const;
    bool ensureBonjourServiceInstalled();
    bool isWindowsServicePresent(const std::wstring &serviceName) const;
    void restartApplication();

    bool isAutostartEnabled() const;
    void setAutostart(bool enabled);

    QCheckBox *m_bleCheckbox = nullptr;
    QCheckBox *m_fullscreenCheckbox = nullptr;
    QCheckBox *m_lowLatencyCheckbox = nullptr;
    QComboBox *m_rendererCombo = nullptr;
    QSystemTrayIcon *m_tray = nullptr;
    QMenu *m_trayMenu = nullptr;
    QAction *m_statusAction = nullptr;

    QCheckBox *m_autostartCheckbox = nullptr;
    QPushButton *m_settingsBtn = nullptr;
    QPushButton *m_listargsBtn = nullptr;
    QPushButton *m_licenseBtn = nullptr;
    QLabel *m_statusLabel = nullptr;

    Updater *m_updater = nullptr;
    QFrame *m_updateBanner = nullptr;
    QLabel *m_updateLabel = nullptr;
    QPushButton *m_updateBtn = nullptr;
    QString m_notifiedVersion;

    QPointer<AirPlayWorker> m_worker;
    QPointer<LogViewer> m_logViewer;

    bool m_running = false;
    bool m_quitting = false;
};

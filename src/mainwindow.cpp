#include "mainwindow.h"
#include "airplayworker.h"
#include "logviewer.h"
#include "mdns_responder.hpp"
#include "mediasinks.h"
#include "updater.h"
#include <windows.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <winsvc.h>
#include <io.h>

#include <QProcess>
#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStandardPaths>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QComboBox>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <QTextStream>

// Share of the monitor's work area (the screen minus the taskbar) that a newly
// opened video window may fill. The video's aspect ratio is always preserved.
static constexpr double kInitialWindowFill = 1.0;

static const wchar_t kVideoWindowTitle[] =
    L"AirPlay Video Stream (ALT+ENTER for Fullscreen)";

struct VideoWindowSearch {
    DWORD pid = 0;
    HWND hwnd = nullptr;
    bool hasDefaultTitle = false;
};

// Callback method that Windows calls for every opened window
static BOOL CALLBACK findVideoWindowProc(HWND hwnd, LPARAM lParam) {
    auto *search = reinterpret_cast<VideoWindowSearch *>(lParam);

    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    if (windowPid != search->pid || !IsWindowVisible(hwnd)) return TRUE;

    wchar_t title[512] = {};
    if (!GetWindowTextW(hwnd, title, 512)) return TRUE;

    const bool defaultTitle = wcsstr(title, L"Direct") && wcsstr(title, L"enderer");
    if (!defaultTitle && wcscmp(title, kVideoWindowTitle) != 0) return TRUE;

    search->hwnd = hwnd;
    search->hasDefaultTitle = defaultTitle;
    return FALSE;
}

// Enlarge (or shrink) the video window to fit its monitor, center it, and
// optionally maximize it with that size to restore down to.
// Returns false when the window is not in a state to be resized.
static bool fitVideoWindowToScreen(HWND hwnd, bool maximize) {
    // Leave fullscreen, maximized and minimized windows alone.
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) != WS_CAPTION || IsZoomed(hwnd) || IsIconic(hwnd)) return false;

    RECT client = {};
    RECT window = {};
    MONITORINFO monitor = {};
    monitor.cbSize = sizeof(monitor);
    if (!GetClientRect(hwnd, &client) || !GetWindowRect(hwnd, &window)
        || !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor)
        || client.right <= 0 || client.bottom <= 0) {
        return false;
    }

    const RECT &work = monitor.rcWork;
    const int workWidth = work.right - work.left;
    const int workHeight = work.bottom - work.top;
    const int frameWidth = (window.right - window.left) - client.right;
    const int frameHeight = (window.bottom - window.top) - client.bottom;

    // Windows 10 and 11 surround windows with invisible resize borders. Let those
    // hang over the edge, so that the visible window reaches the screen's edges.
    RECT visible = window;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                     &visible, sizeof(visible)))) {
        visible = window;
    }
    const int hiddenLeft = visible.left - window.left;
    const int hiddenTop = visible.top - window.top;
    const int hiddenWidth = hiddenLeft + window.right - visible.right;
    const int hiddenHeight = hiddenTop + window.bottom - visible.bottom;

    const double scaleX = (workWidth * kInitialWindowFill + hiddenWidth - frameWidth)
        / client.right;
    const double scaleY = (workHeight * kInitialWindowFill + hiddenHeight - frameHeight)
        / client.bottom;
    const double scale = scaleX < scaleY ? scaleX : scaleY;
    if (scale <= 0) return false;

    const int width = static_cast<int>(client.right * scale + 0.5) + frameWidth;
    const int height = static_cast<int>(client.bottom * scale + 0.5) + frameHeight;

    qInfo("Resizing the video window: usable screen %dx%d, new outer size %dx%d.",
          workWidth, workHeight, width, height);

    // Placement coordinates are relative to the work area, not the screen. This
    // sets the size to restore down to and the maximized state in one step, and
    // does not wait for the GStreamer thread that owns the window.
    WINDOWPLACEMENT placement = {};
    placement.length = sizeof(placement);
    placement.flags = WPF_ASYNCWINDOWPLACEMENT;
    placement.showCmd = maximize ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE;
    placement.rcNormalPosition.left =
        monitor.rcMonitor.left + (workWidth - (width - hiddenWidth)) / 2 - hiddenLeft;
    placement.rcNormalPosition.top =
        monitor.rcMonitor.top + (workHeight - (height - hiddenHeight)) / 2 - hiddenTop;
    placement.rcNormalPosition.right = placement.rcNormalPosition.left + width;
    placement.rcNormalPosition.bottom = placement.rcNormalPosition.top + height;
    const BOOL accepted = SetWindowPlacement(hwnd, &placement);
    if (!accepted) {
        qWarning("Unable to resize the video window (Windows error %lu).",
                 GetLastError());
    }
    return true;
}

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent) {
    ensureSettingsFileExists();
    setupTray();
    setupUI();
    setupUpdater();

    // Bonjour improves device discovery, but the server can also run without it.
    if (ensureBonjourServiceInstalled()) {
        startServer();
    } else {
        if (!m_quitting) {
            m_quitting = true;
            QTimer::singleShot(0, qApp, &QCoreApplication::quit);
        }
        return;
    }
}

MainWindow::~MainWindow() {
    m_quitting = true;
    stopServer();
}

QString MainWindow::userArgumentsPath() const {
    QString appDataPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return appDataPath + "/arguments.txt";
}

QString MainWindow::machineArgumentsPath() const {
    QString programDataPath =
        QProcessEnvironment::systemEnvironment().value("ProgramData");
    if (programDataPath.isEmpty()) {
        programDataPath = "C:/ProgramData";
    }
    return programDataPath + "/uxplay-windows/arguments.txt";
}

QString MainWindow::activeArgumentsPath() const {
    QString machinePath = machineArgumentsPath();
    if (QFile::exists(machinePath)) {
        return machinePath;
    }

    return userArgumentsPath();
}

QString MainWindow::expandEnvironmentVariables(const QString &content) const {
    QString expanded = content;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();

    for (const QString &key : env.keys()) {
        expanded.replace("%" + key + "%", env.value(key), Qt::CaseInsensitive);
    }

    return expanded;
}

void MainWindow::ensureSettingsFileExists() {
    if (QFile::exists(userArgumentsPath()) || QFile::exists(machineArgumentsPath())) {
        return;
    }

    QFileInfo info(userArgumentsPath());
    QDir().mkpath(info.absolutePath());

    QFile file(userArgumentsPath());
    if (file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        QTextStream out(&file);
        out << "-n uxplay-windows -nh";
        file.close();
    }
}

QStringList MainWindow::getArgumentsFromFile() {
    const QString userPath = userArgumentsPath();
    const QString machinePath = machineArgumentsPath();
    const QString selectedPath = activeArgumentsPath();

    qInfo().noquote() << "[arguments] Machine file:"
                      << QDir::toNativeSeparators(machinePath)
                      << (QFile::exists(machinePath) ? "(found)" : "(not found)");
    qInfo().noquote() << "[arguments] User file:"
                      << QDir::toNativeSeparators(userPath)
                      << (QFile::exists(userPath) ? "(found)" : "(not found)");
    qInfo().noquote() << "[arguments] Reading:"
                      << QDir::toNativeSeparators(selectedPath);

    QFile file(selectedPath);
    if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QString content = expandEnvironmentVariables(QTextStream(&file).readAll().trimmed());
        file.close();
        return QProcess::splitCommand(content);
    }

    qWarning().noquote()
        << "[arguments] Unable to read the selected file; using built-in defaults.";
    return QStringList() << "-n" << "uxplay-windows" << "-nh";
}

void MainWindow::setupUI() {
    setWindowTitle("uxplay-windows " + Updater::currentVersion());
    setWindowIcon(QApplication::windowIcon());
    setFixedSize(320, 340);

    auto *central = new QWidget(this);
    setCentralWidget(central);
    auto *layout = new QVBoxLayout(central);

    // Hidden until an update is available
    m_updateBanner = new QFrame(this);
    m_updateBanner->setObjectName("updateBanner");
    m_updateBanner->setStyleSheet(
        "#updateBanner { background: #0067c0; border-radius: 6px; }"
        "#updateBanner QLabel { color: white; }"
    );
    auto *bannerLayout = new QHBoxLayout(m_updateBanner);
    m_updateLabel = new QLabel(m_updateBanner);
    m_updateLabel->setWordWrap(true);
    m_updateBtn = new QPushButton("Update now", m_updateBanner);
    connect(m_updateBtn, &QPushButton::clicked, this, &MainWindow::installUpdate);
    bannerLayout->addWidget(m_updateLabel, 1);
    bannerLayout->addWidget(m_updateBtn);
    m_updateBanner->hide();
    layout->addWidget(m_updateBanner);

    m_statusLabel = new QLabel("Initializing...", this);
    m_statusLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(m_statusLabel);

    // Bluetooth Discovery Checkbox
    m_bleCheckbox = new QCheckBox("Enable Bluetooth Discovery", this);
    QSettings settings;
    m_bleCheckbox->setChecked(settings.value("ble_enabled", true).toBool());
    connect(m_bleCheckbox, &QCheckBox::toggled, this, &MainWindow::toggleBle);
    layout->addWidget(m_bleCheckbox);

    m_autostartCheckbox = new QCheckBox("Open uxplay-windows at login", this);
    m_autostartCheckbox->setChecked(isAutostartEnabled());
    connect(m_autostartCheckbox, &QCheckBox::toggled,
            this, &MainWindow::toggleAutostart);
    layout->addWidget(m_autostartCheckbox);

    // Open maximized checkbox
    m_maximizeCheckbox = new QCheckBox("Open maximized", this);
    m_maximizeCheckbox->setChecked(
        settings.value("open_maximized", true).toBool()
    );
    connect(m_maximizeCheckbox, &QCheckBox::toggled, this,
            &MainWindow::toggleOpenMaximized);
    layout->addWidget(m_maximizeCheckbox);

    m_lowLatencyCheckbox = new QCheckBox("Reduce sound delay", this);
    m_lowLatencyCheckbox->setChecked(
        settings.value("low_latency_audio", true).toBool()
    );
    connect(m_lowLatencyCheckbox, &QCheckBox::toggled, this, [this](bool checked) {
        QSettings().setValue("low_latency_audio", checked);
        m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)",
                            QSystemTrayIcon::Information, 3000);
    });
    layout->addWidget(m_lowLatencyCheckbox);

    // Renderer dropdown
    m_rendererCombo = new QComboBox(this);
    m_rendererCombo->addItem("Video Renderer (Auto)", "auto");
    m_rendererCombo->addItem("D3D11", "d3d11");
    m_rendererCombo->addItem("D3D12", "d3d12");
    m_rendererCombo->addItem("Audio Only", "audio-only");

    {
        QString saved = settings.value("renderer_mode", "auto").toString();
        int idx = m_rendererCombo->findData(saved);
        if (idx >= 0) m_rendererCombo->setCurrentIndex(idx);
    }

    connect(m_rendererCombo,
            QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onRendererChanged);

    layout->addWidget(m_rendererCombo);


    m_settingsBtn = new QPushButton("Edit UxPlay Arguments (Advanced)", this);
    connect(m_settingsBtn, &QPushButton::clicked, this, &MainWindow::openSettingsFile);
    layout->addWidget(m_settingsBtn);

    m_listargsBtn = new QPushButton("List UxPlay arguments", this);
    connect(m_listargsBtn, &QPushButton::clicked, this, &MainWindow::openListArgsFile);
    layout->addWidget(m_listargsBtn);

    auto *logButton = new QPushButton("Open current log", this);
    connect(logButton, &QPushButton::clicked, this, &MainWindow::openCurrentLog);
    layout->addWidget(logButton);

    m_licenseBtn = new QPushButton("License Information", this);
    connect(m_licenseBtn, &QPushButton::clicked, this, &MainWindow::showLicense);
    layout->addWidget(m_licenseBtn);

    layout->addStretch();
    updateStatus();
}

void MainWindow::openSettingsFile() {
    QString filePath = activeArgumentsPath();
    QDesktopServices::openUrl(QUrl::fromLocalFile(filePath));
    
    m_tray->showMessage("Settings", "Restart the app to apply new arguments.", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::openListArgsFile() {
    QString filePath = QApplication::applicationDirPath() + "/resources/uxplay_arguments_list.txt";
    QFile::setPermissions(filePath, QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther);
    QDesktopServices::openUrl(QUrl::fromLocalFile(filePath));
}

void MainWindow::openCurrentLog() {
    const QString path = qApp->property("sessionLogPath").toString();
    if (path.isEmpty()) {
        QMessageBox::warning(this, "Logging unavailable", "No session log is available.");
        return;
    }
    if (!m_logViewer) {
        m_logViewer = new LogViewer(path, this);
        m_logViewer->setAttribute(Qt::WA_DeleteOnClose);
    }
    m_logViewer->showNormal();
    m_logViewer->raise();
    m_logViewer->activateWindow();
}

void MainWindow::setupTray() {
    m_tray = new QSystemTrayIcon(this);
    QIcon trayIcon;
    QString icoPath = QApplication::applicationDirPath() + "/resources/icon.ico";
    trayIcon = QIcon(icoPath);
    if (trayIcon.isNull()) {
        trayIcon = QApplication::style()->standardIcon(QStyle::SP_MediaPlay);
    }
    m_tray->setIcon(trayIcon);
    m_tray->setToolTip("uxplay-windows");

    m_trayMenu = new QMenu(this);
    m_trayMenu->addAction("Open current log", this, &MainWindow::openCurrentLog);
    m_trayMenu->addAction("Check for updates", this, [this]() {
        m_updater->check(true);
    });
    m_trayMenu->addAction("Quit", this, &MainWindow::quit);
    m_trayMenu->addAction("Restart", this, &MainWindow::restartApplication);

    m_tray->setContextMenu(m_trayMenu);
    
    connect(m_tray, &QSystemTrayIcon::activated, this, &MainWindow::onTrayActivated);
    m_tray->show();
}

void MainWindow::setupUpdater() {
    m_updater = new Updater(this);

    connect(m_updater, &Updater::updateAvailable, this, [this](const QString &version) {
        m_updateLabel->setText("Version " + version + " is available");
        m_updateBtn->setText("Update now");
        m_updateBtn->setEnabled(true);
        if (m_updateBanner->isHidden()) {
            m_updateBanner->show();
            setFixedSize(320, 400);
        }

        // Automatic checks repeat, so notify only once per version.
        if (m_notifiedVersion != version) {
            m_notifiedVersion = version;
            m_tray->showMessage(
                "uxplay-windows",
                "Version " + version + " is available. Open uxplay-windows to update.",
                QSystemTrayIcon::Information, 5000);
        }
    });
    connect(m_updater, &Updater::upToDate, this, [this]() {
        m_tray->showMessage(
            "uxplay-windows",
            "You have the latest version (" + Updater::currentVersion() + ").",
            QSystemTrayIcon::Information, 3000);
    });
    connect(m_updater, &Updater::checkFailed, this, [this](const QString &message) {
        m_tray->showMessage("Unable to check for updates", message,
                            QSystemTrayIcon::Warning, 3000);
    });
    connect(m_updater, &Updater::downloadProgress, this, [this](int percent) {
        m_updateBtn->setText(QString("%1%").arg(percent));
    });
    connect(m_updater, &Updater::downloadFailed, this, [this](const QString &message) {
        m_updateLabel->setText("Version " + m_updater->available().version
                               + " is available");
        m_updateBtn->setText("Try again");
        m_updateBtn->setEnabled(true);
        QMessageBox::warning(this, "Update failed", message);
    });
    connect(m_updater, &Updater::readyToInstall, this, [this](const QString &path) {
        m_updateLabel->setText("Installing...");
        qApp->setProperty("updateInstallerPath", path);

        // main() starts the installer once the app has released its files.
        m_quitting = true;
        stopServer();
        QTimer::singleShot(0, qApp, []() {
            QCoreApplication::exit(MainWindow::UpdateExitCode);
        });
    });

    m_updater->startAutomaticChecks();
}

void MainWindow::installUpdate() {
    if (!Updater::isInstalledCopy() || !m_updater->available().isInstallable()) {
        QDesktopServices::openUrl(m_updater->available().pageUrl);
        return;
    }

    m_updateLabel->setText("Downloading update...");
    m_updateBtn->setText("0%");
    m_updateBtn->setEnabled(false);
    m_updater->download();
}

void MainWindow::onTrayActivated(QSystemTrayIcon::ActivationReason reason) {
    if (reason == QSystemTrayIcon::Trigger) {
        isVisible() ? hide() : showNormal();
    }
}

void MainWindow::toggleBle(bool checked) {
    QSettings settings;
    
    if (settings.value("ble_enabled").toBool() == checked) {
        return;
    }

    settings.setValue("ble_enabled", checked);
    
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::toggleOpenMaximized(bool checked) {
    QSettings settings;
    if (settings.value("open_maximized", true).toBool() == checked) {
        return;
    }

    settings.setValue("open_maximized", checked);
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::onRendererChanged(int /*index*/) {
    if (!m_rendererCombo) return;

    QString mode = m_rendererCombo->currentData().toString();

    QSettings settings;
    QString saved = settings.value("renderer_mode", "auto").toString();
    if (saved == mode) return;

    settings.setValue("renderer_mode", mode);
    m_tray->showMessage("uxplay-windows", "Please restart the uxplay-windows to apply changes.\n(Right-click the Tray Icon)", 
                        QSystemTrayIcon::Information, 3000);
}

void MainWindow::applyRendererArgs(QStringList &args) {
    QString mode = "auto";
    if (m_rendererCombo) {
        mode = m_rendererCombo->currentData().toString();
    }

    if (mode == "auto") {
        return;
    }

    // An explicitly selected GUI renderer overrides any -vs option from the
    // arguments file. In Auto mode, keep the file's -vs option unchanged.
    for (int i = 0; i < args.size();) {
        if (args[i] == "-vs") {
            args.removeAt(i);
            if (i < args.size()) {
                args.removeAt(i);
            }
            continue;
        }
        ++i;
    }

    if (mode == "d3d11") {
        args << "-vs" << "d3d11videosink";
    } else if (mode == "d3d12") {
        args << "-vs" << "d3d12videosink";
    } else if (mode == "audio-only") {
        args << "-vs" << "0";
    }
}

void MainWindow::applyAudioArgs(QStringList &args) {
    if (!m_lowLatencyCheckbox || !m_lowLatencyCheckbox->isChecked()) return;

    // Options in the arguments file take precedence.
    if (!args.contains("-vsync")) {
        args << "-vsync" << "no";
    }
    // Unlike the default sink, wasapisink fails when there is no audio device.
    if (!args.contains("-as") && !args.contains("-a") && waveOutGetNumDevs() > 0) {
        args << "-as" << kLowLatencyAudioSink;
    }
}

void MainWindow::startServer() {
    if (m_worker && m_worker->isRunning()) return;

    QString appData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(appData);
    
    QStringList args = getArgumentsFromFile();
    
    int bleIdx = args.indexOf("-ble");
    if (bleIdx != -1) {
        args.removeAt(bleIdx);
        if (bleIdx < args.size() && !args[bleIdx].startsWith("-")) {
            args.removeAt(bleIdx);
        }
    }

    applyRendererArgs(args);
    applyAudioArgs(args);
    qInfo().noquote() << "[arguments] Using:" << args.join(' ');

    // Only add -ble and start beacon if checkbox is checked
    if (!m_bleCheckbox) return;
    if (m_bleCheckbox->isChecked()) {
        QString bleFilePath = QDir::toNativeSeparators(appData + "/uxplay_status.ble");
        args << "-ble" << bleFilePath;
        startBluetoothBeacon
    (bleFilePath);
    } else {
        stopBluetoothBeacon();
    }

    m_worker = new AirPlayWorker(this);
    m_worker->setArgs(args);

    connect(m_worker, &AirPlayWorker::started, this, &MainWindow::onAirplayStarted);
    connect(m_worker, &AirPlayWorker::stopped, this, &MainWindow::onAirplayStopped);
    connect(m_worker, &AirPlayWorker::errorOccurred, this, &MainWindow::onAirplayError);
    connect(m_worker, &AirPlayWorker::finished, m_worker.data(), &QObject::deleteLater);

    m_worker->start();
}

void MainWindow::stopServer() {
    stopBluetoothBeacon();
    if (m_worker) {
        m_worker->disconnect();
        if (m_worker->isRunning()) {
            QMetaObject::invokeMethod(m_worker.data(), &AirPlayWorker::stopAirplay, Qt::QueuedConnection);
            if (!m_worker->wait(1000)) {
                m_worker->terminate();
            }
        }
        m_worker = nullptr;
    }
    m_running = false;
    updateStatus();
}


void MainWindow::onAirplayStarted() {
    m_running = true;
    updateStatus();

    qInfo("AirPlay server started.");

    // Only explicitly selected Direct3D sinks are known to support Alt+Enter,
    // so leave the title of automatically selected sink windows unchanged.
    const bool renameWindow = m_rendererCombo
        && m_rendererCombo->currentData().toString() != "auto";

    // Watch for the video window. Each new window is resized once, after its size
    // has settled, so that later resizing by the user is respected.
    QTimer *monitorTimer = new QTimer(this);
    connect(monitorTimer, &QTimer::timeout, this,
            [this, monitorTimer, renameWindow, current = HWND(nullptr),
             lastSize = SIZE{0, 0}, fitted = false, reported = false]() mutable {
        if (!m_running) {
            monitorTimer->stop();
            monitorTimer->deleteLater();
            return;
        }

        VideoWindowSearch search;
        search.pid = GetCurrentProcessId();
        EnumWindows(findVideoWindowProc, reinterpret_cast<LPARAM>(&search));

        if (search.hwnd != current) {
            current = search.hwnd;
            lastSize = SIZE{0, 0};
            fitted = false;
            reported = false;
        }
        if (!current) return;

        if (renameWindow && search.hasDefaultTitle) {
            qInfo("Found renderer window; updating its title.");
            SetWindowTextW(current, kVideoWindowTitle);
        }

        if (fitted && reported) return;
        RECT client = {};
        if (!GetClientRect(current, &client)) return;
        if (client.right > 0 && client.right == lastSize.cx
            && client.bottom == lastSize.cy) {
            if (fitted) {
                qInfo("The video window is now %ldx%ld.", client.right, client.bottom);
                reported = true;
                return;
            }
            // A fullscreen window is fitted once it returns to being a window.
            const bool maximize =
                m_maximizeCheckbox && m_maximizeCheckbox->isChecked();
            fitted = fitVideoWindowToScreen(current, maximize);
            if (fitted) {
                qInfo("Fitted the video window to the screen (was %ldx%ld).",
                      client.right, client.bottom);
            }
        }
        lastSize = SIZE{client.right, client.bottom};
    });
    monitorTimer->start(250);
}

void MainWindow::onAirplayStopped() {
    m_running = false;
    updateStatus();
    
    if (!m_quitting) {
        qDebug() << "Session ended, restarting server to stay ready...";
        QTimer::singleShot(1000, this, &MainWindow::startServer);
    }
}

void MainWindow::onAirplayError(const QString &message) {
    qCritical().noquote() << message;
    m_tray->showMessage("uxplay-windows", message, QSystemTrayIcon::Warning, 3000);
}

void MainWindow::toggleAutostart(bool checked) {
    setAutostart(checked);
    updateStatus();
}

bool MainWindow::isAutostartEnabled() const {
    QSettings reg("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    return reg.contains("uxplay-windows");
}

void MainWindow::setAutostart(bool enabled) {
    QSettings reg("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Run", QSettings::NativeFormat);
    if (enabled) {
        QString path = QDir::toNativeSeparators(QApplication::applicationFilePath());
        reg.setValue("uxplay-windows", "\"" + path + "\"");
    } else {
        reg.remove("uxplay-windows");
    }
}

void MainWindow::startBluetoothBeacon(const QString &path) {
    if (m_beacon && m_beacon->state() != QProcess::NotRunning)
        return;

    QString exe = QApplication::applicationDirPath() + "/uxplay-bluetooth-beacon.exe";
    if (!QFile::exists(exe)) {
        qDebug() << "uxplay-bluetooth-beacon.exe not found";
        return;
    }

    m_beacon = new QProcess(this);
    m_beaconOutput.clear();
    m_beacon->setProcessChannelMode(QProcess::MergedChannels);

    connect(m_beacon, &QProcess::readyRead, this, [this]() {
        forwardBluetoothOutput();
    });
    connect(m_beacon, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        forwardBluetoothOutput(true);
    });
    connect(m_beacon, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
        qWarning().noquote() << "Bluetooth beacon:" << m_beacon->errorString();
    });

    // Pass the explicit path to the beacon file
    m_beacon->start(exe, {"--path", path});
    qDebug() << "Beacon process started watching:" << path;
}

void MainWindow::forwardBluetoothOutput(bool finished) {
    // Reads can split lines or UTF-8 characters. Reassemble each line before
    // writing so diagnostics from another source cannot land inside it.
    m_beaconOutput += m_beacon->readAll();
    qsizetype newline;
    while ((newline = m_beaconOutput.indexOf('\n')) >= 0) {
        _write(_fileno(stdout), m_beaconOutput.constData(), unsigned(newline + 1));
        m_beaconOutput.remove(0, newline + 1);
    }
    if (finished && !m_beaconOutput.isEmpty()) {
        m_beaconOutput += '\n';
        _write(_fileno(stdout), m_beaconOutput.constData(), unsigned(m_beaconOutput.size()));
        m_beaconOutput.clear();
    }
}

void MainWindow::stopBluetoothBeacon() {
    if (!m_beacon) return;
    
    qDebug() << "Stopping beacon process";
    if (m_beacon->state() != QProcess::NotRunning) {
        m_beacon->terminate();
        if (!m_beacon->waitForFinished(500)) {
            qDebug() << "Beacon didn't terminate, killing";
            m_beacon->kill();
            m_beacon->waitForFinished(100);
        }
    }
    
    delete m_beacon;
    m_beacon = nullptr;
    qDebug() << "Beacon stopped and cleaned up";
}

void MainWindow::showLicense() {
    QString path = QApplication::applicationDirPath() + "/LICENSE.rtf";
    if (QFile::exists(path)) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
    } else qDebug() << "License file not found:" << path;
}

void MainWindow::quit() {
    m_quitting = true;
    stopServer();
    QApplication::quit();
}

void MainWindow::closeEvent(QCloseEvent *event) {
    if (!m_quitting) {
        hide();
        event->ignore();
    } else {
        event->accept();
    }
}

void MainWindow::updateStatus() {
    QString status = m_running ? "UxPlay server running" : "UxPlay server stopped";
    m_statusLabel->setText(status);
    m_autostartCheckbox->setChecked(isAutostartEnabled());
}

bool MainWindow::isWindowsServicePresent(const std::wstring& serviceName) const {
    SC_HANDLE hSCM = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!hSCM) return false;

    SC_HANDLE hSvc = OpenServiceW(hSCM, serviceName.c_str(), SERVICE_QUERY_STATUS);
    if (!hSvc) {
        DWORD err = GetLastError();
        CloseServiceHandle(hSCM);
        return err != ERROR_SERVICE_DOES_NOT_EXIST;
    }

    CloseServiceHandle(hSvc);
    CloseServiceHandle(hSCM);
    return true;
}

bool MainWindow::ensureBonjourServiceInstalled() {
    const std::wstring serviceName = L"Bonjour Service";

    if (isWindowsServicePresent(serviceName)) {
        return true;
    }

    int choice = QMessageBox::question(
        this,
        "Bonjour Service Not Installed",
        "Bonjour Service is not installed. Installing it is recommended for "
        "reliable AirPlay device discovery (mDNS).\n\n"
        "Do you want to install it now?",
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::Yes
    );

    if (choice != QMessageBox::Yes) {
        QMessageBox::warning(
            this,
            "Continuing Without Bonjour",
            "You can continue without Bonjour, but the following conditions "
            "must be met:\n\n"
            "1. Both devices must be connected to the same local network.\n"
            "2. Bluetooth must be enabled on both devices.\n"
            "3. Bluetooth Discovery must remain enabled in uxplay-windows.\n\n"
            "Without Bonjour, your devices may still be unable to find each other."
        );
        return true;
    }

    QMessageBox::information(
        this,
        "Installing Bonjour Service",
        "Starting installation of 'Bonjour Service'. Follow any UAC prompt."
    );

    int rc = mdns::MdnsResponder::install();

    // Re-check after install to be safe.
    if (rc == 0 && isWindowsServicePresent(serviceName)) {
        QMessageBox::information(
            this,
            "Installation Complete",
            "Bonjour Service installed successfully.\nThe application will restart."
        );
        restartApplication();
        return false; // do not start server in this instance
    }

    QMessageBox::critical(
        this,
        "Installation Failed",
        "Failed to install 'Bonjour Service'.\n\n"
        "The application will now exit."
    );
    return false;
}

void MainWindow::restartApplication() {
    m_quitting = true;
    stopServer();

    // Let main() release the single-instance pipe before starting the
    // replacement process. Starting it here would make it mistake this
    // still-running process for the instance it should activate.
    QTimer::singleShot(0, qApp, []() {
        QCoreApplication::exit(MainWindow::RestartExitCode);
    });
}

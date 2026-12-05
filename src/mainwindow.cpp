/*
 * Fujisan - Modern Atari Emulator
 * Copyright (c) 2025 Paulo Garcia (8bitrelics.com)
 *
 * Licensed under the MIT License. See LICENSE file for details.
 */

#ifdef _WIN32
#include "windows_compat.h"
#endif

#include "mainwindow.h"
#include "macosfullscreen.h"
#include "keyboardjoystickmap.h"
#include "version.h"  // For FUJISAN_FULL_VERSION_STRING
#include "zipmedia.h"
#include <QInputDialog>
#include <QApplication>
#include <QAbstractScrollArea>
#include <QComboBox>
#include <QLineEdit>
#include <QMessageBox>
#include <QCloseEvent>
#include <QResizeEvent>
#include <QKeyEvent>
#include <QPlainTextEdit>
#include <QTextEdit>
#include <QStatusBar>
#include <QVBoxLayout>
#include <QDebug>
#include <QPainter>
#include <QPixmap>
#include <QTimer>
#include <QThread>
#include <QFileDialog>
#include <QFileInfo>
#include <QDateTime>
#include <QMetaObject>
#include <QElapsedTimer>
#include <QCoreApplication>
#include <QProcess>

#include "fujinetprocessmanager.h"
#include "fujinetbinarymanager.h"
#include "fujinetwidget.h"

// Debug control - uncomment to enable verbose disk I/O logging
// #define DEBUG_DISK_IO

namespace {

struct JoystickSettingsSnapshot {
    bool master = true;
    QString device1 = QStringLiteral("keyboard");
    QString device2 = QStringLiteral("keyboard");
    bool effKbd0 = false;
    bool effKbd1 = false;
    bool swap = false;
    QString preset0 = QStringLiteral("numpad");
    QString preset1 = QStringLiteral("wasd");
    // Encoded custom key maps (keyboardjoystickmap.h); empty = derive from preset.
    QString map0;
    QString map1;
};

JoystickSettingsSnapshot readJoystickSettingsSnapshot(QSettings& settings)
{
    JoystickSettingsSnapshot sn;
    sn.master = settings.value(QStringLiteral("input/joystickEnabled"), true).toBool();
    sn.device1 = settings.value(QStringLiteral("input/joystick1Device"), QStringLiteral("keyboard")).toString();
    sn.device2 = settings.value(QStringLiteral("input/joystick2Device"), QStringLiteral("keyboard")).toString();
    const bool kbd0Saved = settings.value(QStringLiteral("input/kbdJoy0Enabled"), false).toBool();
    const bool kbd1Saved = settings.value(QStringLiteral("input/kbdJoy1Enabled"), false).toBool();
    sn.swap = settings.value(QStringLiteral("input/swapJoysticks"), false).toBool();
    sn.preset0 = settings.value(QStringLiteral("input/joystick1Preset"), QStringLiteral("numpad")).toString();
    sn.preset1 = settings.value(QStringLiteral("input/joystick2Preset"), QStringLiteral("wasd")).toString();
    sn.map0 = settings.value(QStringLiteral("input/joy0KeyMap"), QString()).toString();
    sn.map1 = settings.value(QStringLiteral("input/joy1KeyMap"), QString()).toString();
    sn.effKbd0 = sn.master && (sn.device1 == QStringLiteral("keyboard")) && kbd0Saved;
    sn.effKbd1 = sn.master && (sn.device2 == QStringLiteral("keyboard")) && kbd1Saved;
    return sn;
}

/* Quit: netsio_shutdown() unblock + finalizeShutdown usually completes in well under 1s.
 * Cap GUI wait before QThread::terminate() so closing the window does not sit at 8s. */
constexpr int kEmulatorThreadQuitWaitMs = 2500;
constexpr int kPostTerminatePollIterations = 25; /* 25 * kPostTerminatePollIntervalMs */
constexpr int kPostTerminatePollIntervalMs = 100;
constexpr int kFujiNetOrphanKillWaitMs = 800;

} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_emulator(new AtariEmulator(nullptr))
    , m_emulatorThread(new QThread(this))
    , m_emulatorWidget(nullptr)
    , m_tcpServer(new TCPServer(m_emulator, this, this))
    , m_fujinetProcessManager(new FujiNetProcessManager(this))
    , m_fujinetBinaryManager(new FujiNetBinaryManager(this))
    , m_fujinetService(new FujiNetService(this))
    , m_fujinetIntentionalRestart(false)
    , m_fujinetRestartCount(0)
    , m_fujinetFirstRestartTime(0)
    , m_keepAspectRatio(true)
    , m_startInFullscreen(false)
    , m_isInCustomFullscreen(false)
    , m_fullscreenWidget(nullptr)
    , m_fullscreenEmulatorWidget(nullptr)
    , m_netSIOEnabled(false)
    , m_pasteTimer(new QTimer(this))
    , m_pasteIndex(0)
    , m_originalEmulationSpeed(100)
    , m_profileManager(new ConfigurationProfileManager(this))
    , m_diskDrive1(nullptr)
    , m_mediaPeripheralsDock(nullptr)
    , m_mediaPeripheralsDockWidget(nullptr)
    , m_mediaToggleButton(nullptr)
    , m_logoLabel(nullptr)
    , m_fastbasicBuildPanel(nullptr)
{
    setWindowTitle(QString("Fujisan %1").arg(FUJISAN_VERSION));
    setMinimumSize(800, 600);
    resize(1440, 960);

#ifdef Q_OS_MACOS
    // Disable automatic macOS fullscreen to prevent duplicate menu items
    setWindowFlags(windowFlags() & ~Qt::WindowFullscreenButtonHint);
#endif

    // Style dock areas to be black so they blend with emulator widget background
    setStyleSheet("QMainWindow::separator { background: black; width: 0px; height: 0px; }");

    createMenus();
    createToolBar();
    createEmulatorWidget();
    createDebugger();
    createMediaPeripheralsDock();
    createStatusBarWidgets();

    // Enable hybrid disk activity system
    m_emulator->setDiskActivityCallback([](int driveNumber, bool isWriting) {
        // Activity callback handled via Qt signals
    });

    // Setup paste timer
    m_pasteTimer->setSingleShot(false);
    m_pasteTimer->setInterval(75); // 75ms for character/clear cycle
    connect(m_pasteTimer, &QTimer::timeout, this, &MainWindow::sendNextCharacter);

    // Move the emulator to its worker thread BEFORE loadInitialSettings.
    // loadInitialSettings runs emulator init via BlockingQueuedConnection so
    // all timer starts (frame timer, joystick poll timer) happen on the worker.
    m_emulator->moveToThread(m_emulatorThread);
    connect(m_emulatorThread, &QThread::finished, m_emulator, &QObject::deleteLater);
    m_emulatorThread->start();

    loadInitialSettings();
    loadVideoSettings();

    // Show initial status message
    statusBar()->showMessage("Fujisan ready", 3000);

    // Auto-start TCP Server if enabled in settings
    QSettings settings;
    bool tcpEnabled = settings.value("emulator/tcpServerEnabled", true).toBool();
    int tcpPort = settings.value("emulator/tcpServerPort", 6502).toInt();

    if (tcpEnabled && m_tcpServer && !m_tcpServer->isRunning()) {
        bool success = m_tcpServer->startServer(tcpPort);
        if (success) {
            m_tcpServerAction->setChecked(true);
            m_tcpServerAction->setText("&TCP Server (Running)");
            qDebug() << "TCP Server auto-started on localhost:" << tcpPort;
        } else {
            qDebug() << "Failed to auto-start TCP Server on port" << tcpPort;
        }
    }

    // Connect FujiNet process manager signals
    connect(m_fujinetProcessManager, &FujiNetProcessManager::stateChanged,
            this, &MainWindow::onFujiNetProcessStateChanged);

    // Connect FujiNet service signals
    connect(m_fujinetService, &FujiNetService::connected,
            this, &MainWindow::onFujiNetConnected);
    connect(m_fujinetService, &FujiNetService::disconnected,
            this, &MainWindow::onFujiNetDisconnected);
    connect(m_fujinetService, &FujiNetService::driveStatusUpdated,
            this, &MainWindow::onFujiNetDriveStatusUpdated);

    // Connect FujiNet file copy progress signals
    connect(m_fujinetService, &FujiNetService::copyProgress,
            this, [this](int percent, const QString& filename) {
                statusBar()->showMessage(QString("Copying %1 to FujiNet SD: %2%").arg(filename).arg(percent));
            });
    connect(m_fujinetService, &FujiNetService::copySuccess,
            this, [this](const QString& sdPath) {
                statusBar()->showMessage(QString("Successfully copied to FujiNet SD: %1").arg(sdPath), 3000);
            });
    connect(m_fujinetService, &FujiNetService::copyFailed,
            this, [this](const QString& error) {
                statusBar()->showMessage(QString("Copy failed: %1").arg(error), 5000);
                QMessageBox::warning(this, "FujiNet Copy Error",
                                   QString("Failed to copy file to FujiNet SD folder:\n\n%1").arg(error));
            });

    // Connect FujiNet mount/unmount result signals
    connect(m_fujinetService, &FujiNetService::mountSuccess,
            this, [this](int deviceSlot) {
                int driveNumber = deviceSlot + 1;
                statusBar()->showMessage(QString("Successfully mounted disk to FujiNet D%1").arg(driveNumber), 3000);

                // Hide copy progress spinner
                DiskDriveWidget* driveWidget = (driveNumber == 1) ? m_diskDrive1 :
                                                m_mediaPeripheralsDock->getDriveWidget(driveNumber);
                if (driveWidget) {
                    driveWidget->showCopyProgress(false);
                }

                // Auto-refresh FujiNet CONFIG if it's showing drive slots screen
                // Only inject TABs if CONFIG is actually on the drive slots screen
                if (m_emulator->isConfigDriveSlotsScreen()) {
                    QTimer::singleShot(100, this, [this]() {
                        m_emulator->injectAKey(AKEY_TAB);
                    });
                    QTimer::singleShot(200, this, [this]() {
                        m_emulator->injectAKey(AKEY_TAB);
                    });
                }
            });
    connect(m_fujinetService, &FujiNetService::mountFailed,
            this, [this](int deviceSlot, const QString& error) {
                int driveNumber = deviceSlot + 1;
                statusBar()->showMessage(QString("Failed to mount to FujiNet D%1: %2").arg(driveNumber).arg(error), 5000);

                // Hide copy progress spinner
                DiskDriveWidget* driveWidget = (driveNumber == 1) ? m_diskDrive1 :
                                                m_mediaPeripheralsDock->getDriveWidget(driveNumber);
                if (driveWidget) {
                    driveWidget->showCopyProgress(false);
                }

                // Offer retry option to the user
                QMessageBox msgBox(this);
                msgBox.setIcon(QMessageBox::Warning);
                msgBox.setWindowTitle("FujiNet Mount Error");
                msgBox.setText(QString("Failed to mount disk to FujiNet D%1").arg(driveNumber));
                msgBox.setInformativeText(QString("Error: %1\n\nWould you like to retry?").arg(error));
                msgBox.setStandardButtons(QMessageBox::Retry | QMessageBox::Cancel);
                msgBox.setDefaultButton(QMessageBox::Retry);

                if (msgBox.exec() == QMessageBox::Retry) {
                    // Get the last disk path from the drive widget
                    if (driveWidget && driveWidget->hasDisk()) {
                        QString diskPath = driveWidget->getDiskPath();
                        statusBar()->showMessage(QString("Retrying mount to FujiNet D%1...").arg(driveNumber), 3000);
                        // Re-insert the disk, which will trigger the mount process again
                        driveWidget->insertDisk(diskPath);
                    }
                }
            });
    connect(m_fujinetService, &FujiNetService::unmountSuccess,
            this, [this](int deviceSlot) {
                int driveNumber = deviceSlot + 1;
                statusBar()->showMessage(QString("Successfully ejected disk from FujiNet D%1").arg(driveNumber), 3000);

                // Auto-refresh FujiNet CONFIG if it's showing drive slots screen
                // Only inject TABs if CONFIG is actually on the drive slots screen
                if (m_emulator->isConfigDriveSlotsScreen()) {
                    QTimer::singleShot(100, this, [this]() {
                        m_emulator->injectAKey(AKEY_TAB);
                    });
                    QTimer::singleShot(200, this, [this]() {
                        m_emulator->injectAKey(AKEY_TAB);
                    });
                }
            });
    connect(m_fujinetService, &FujiNetService::unmountFailed,
            this, [this](int deviceSlot, const QString& error) {
                int driveNumber = deviceSlot + 1;
                statusBar()->showMessage(QString("Failed to eject from FujiNet D%1: %2").arg(driveNumber).arg(error), 5000);

                // Offer retry option to the user
                QMessageBox msgBox(this);
                msgBox.setIcon(QMessageBox::Warning);
                msgBox.setWindowTitle("FujiNet Eject Error");
                msgBox.setText(QString("Failed to eject disk from FujiNet D%1").arg(driveNumber));
                msgBox.setInformativeText(QString("Error: %1\n\nWould you like to retry?").arg(error));
                msgBox.setStandardButtons(QMessageBox::Retry | QMessageBox::Cancel);
                msgBox.setDefaultButton(QMessageBox::Retry);

                if (msgBox.exec() == QMessageBox::Retry) {
                    statusBar()->showMessage(QString("Retrying eject from FujiNet D%1...").arg(driveNumber), 3000);
                    // Retry the unmount
                    m_fujinetService->unmount(deviceSlot);
                }
            });

    // Initialize NetSIO state once the event loop is running.
    // On Windows, QProcess::start() and QTimer need the event loop active.
    // QTimer::singleShot(0, ...) defers to the first event loop iteration,
    // which is right after QApplication::exec() starts — the same context
    // where the Settings dialog path works.
    QTimer::singleShot(0, this, [this]() {
        QSettings s("8bitrelics", "Fujisan");
        bool netSIOEnabled = s.value("media/netSIOEnabled", false).toBool();
        onNetSIOEnabledChanged(netSIOEnabled);
        updateFujiNetStatus();
    });

    installChromeFocusRestore();

    qDebug() << "Fujisan initialized successfully";
}

void MainWindow::kickEmulatorWorkerShutdown()
{
    if (!m_emulator || !m_emulatorThread || !m_emulatorThread->isRunning()) {
        return;
    }
    AtariEmulator* emu = m_emulator;
    // Keep m_emulator until delete succeeds so ~MainWindow does not run shutdown/delete
    // on a worker-affined emulator if this path fails partway.
    disconnect(m_emulatorThread, &QThread::finished, emu, &QObject::deleteLater);
    // Stop the frame loop from re-arming; the worker will then run full teardown and
    // re-home the QObject tree to the GUI thread before quitting.
    emu->requestShutdown();
#ifdef NETSIO
    /* Idempotent when !netsio_initialized (atari800 0018); unblocks recv/select if NetSIO was ever on. */
    emu->netsioShutdownFromOtherThreadForQuit();
#endif
    if (!QMetaObject::invokeMethod(emu, "finalizeShutdownOnWorkerAndRehomeToGui",
                                   Qt::QueuedConnection)) {
        qWarning() << "Failed to queue finalizeShutdownOnWorkerAndRehomeToGui on emulator thread";
        m_emulatorThread->quit();
    }
}

void MainWindow::joinEmulatorWorkerShutdown()
{
    if (!m_emulatorThread) {
        m_emulator = nullptr;
        return;
    }
    AtariEmulator* emu = m_emulator;
    if (!m_emulatorThread->isRunning()) {
        // Already stopped.
        if (emu && emu->thread() == QCoreApplication::instance()->thread()) {
            delete emu;
        }
        m_emulator = nullptr;
        return;
    }
    if (!m_emulatorThread->wait(kEmulatorThreadQuitWaitMs)) {
        qWarning() << "Emulator thread did not stop in time; forcing termination";
        m_emulatorThread->terminate();
        for (int i = 0; i < kPostTerminatePollIterations && m_emulatorThread->isRunning(); ++i) {
            m_emulatorThread->wait(kPostTerminatePollIntervalMs);
        }
        if (m_emulatorThread->isRunning()) {
            qCritical() << "Emulator thread still running after terminate; detaching QThread to avoid UB";
            QThread* t = m_emulatorThread;
            m_emulatorThread = nullptr;
            t->setParent(nullptr);
            // Drop any cross-thread events still queued for emu so the GUI loop does not
            // dispatch them to a worker-affined object after we return.
            if (emu) {
                QCoreApplication::removePostedEvents(emu);
            }
            m_emulator = nullptr;
            return;
        }
    }
    if (emu && emu->thread() != QCoreApplication::instance()->thread()) {
        qWarning() << "Emulator was not moved to GUI thread; skipping delete to avoid undefined behavior";
        QCoreApplication::removePostedEvents(emu);
        m_emulator = nullptr;
        return;
    }
    if (emu) {
        delete emu;
    }
    m_emulator = nullptr;
}

void MainWindow::stopEmulatorWorkerIfRunning()
{
    if (!m_emulator || !m_emulatorThread || !m_emulatorThread->isRunning()) {
        return;
    }
    kickEmulatorWorkerShutdown();
    joinEmulatorWorkerShutdown();
}

void MainWindow::shutdownFujiNetOnQuit()
{
    QElapsedTimer timer;
    timer.start();
    // Quit path: stopping FujiNet-PC makes the HTTP health check fail. Without this,
    // onFujiNetDisconnected() can run after hide() and show the "FujiNet-PC has
    // disconnected" dialog on an invisible main window. Mirror resetFujiNet().
    m_fujinetIntentionalRestart = true;
    if (m_fujinetService) {
        m_fujinetService->stopHealthCheck();
        m_fujinetService->stopDrivePolling();
        m_fujinetService->resetConnectionState();
    }
    if (m_fujinetProcessManager && m_fujinetProcessManager->isRunning()) {
        qDebug() << "shutdownFujiNetOnQuit: stopping managed FujiNet-PC (elapsed" << timer.elapsed() << "ms)";
        m_fujinetProcessManager->stop();
    }
    if (FujiNetProcessManager::isProcessRunningExternally(QStringLiteral("fujinet"))) {
        qDebug() << "shutdownFujiNetOnQuit: detaching orphaned FujiNet-PC kill (elapsed" << timer.elapsed() << "ms)";
        // Fire-and-forget: we do not need the kill to complete before we close. Avoid the
        // 800ms waitForFinished that previously dominated the orphan-cleanup branch.
#ifdef Q_OS_WIN
        QProcess::startDetached(QStringLiteral("taskkill"),
                                {QStringLiteral("/F"), QStringLiteral("/IM"), QStringLiteral("fujinet.exe")});
#else
        QProcess::startDetached(QStringLiteral("pkill"),
                                {QStringLiteral("-9"), QStringLiteral("fujinet")});
#endif
    }
    qDebug() << "shutdownFujiNetOnQuit: done in" << timer.elapsed() << "ms";
}

MainWindow::~MainWindow()
{
    if (qApp) {
        qApp->removeEventFilter(this);
    }

    if (m_quitTeardownDone) {
        // closeEvent already ran the parallel teardown. Just clean up dangling pointers.
        if (m_emulator) {
            // If for some reason the worker was already stopped before quit (no closeEvent
            // path took ownership), the emulator may still need a final cleanup pass.
            if (m_emulator->thread() == QCoreApplication::instance()->thread()) {
                m_emulator->shutdown();
                m_emulator->teardownAudio();
                delete m_emulator;
            }
            m_emulator = nullptr;
        }
        return;
    }

    // Fallback path: app was destroyed without closeEvent (e.g. QApplication::quit chain).
    // Mirror closeEvent's order: kick worker, stop FujiNet on GUI thread, then join.
    kickEmulatorWorkerShutdown();
    shutdownFujiNetOnQuit();
    joinEmulatorWorkerShutdown();
    if (m_emulator) {
        // joinEmulatorWorkerShutdown only deletes the emulator if a worker thread was
        // actually running. If the emulator was already on the GUI thread (no worker),
        // finish the cleanup here.
        m_emulator->shutdown();
        m_emulator->teardownAudio();
        delete m_emulator;
        m_emulator = nullptr;
    }
    m_quitTeardownDone = true;
}

void MainWindow::restoreEmulatorFocus()
{
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::installChromeFocusRestore()
{
    qApp->installEventFilter(this);

    if (m_machineCombo) {
        connect(m_machineCombo, QOverload<int>::of(&QComboBox::activated),
                this, [this](int) { restoreEmulatorFocus(); });
    }
    if (m_profileCombo) {
        connect(m_profileCombo, QOverload<int>::of(&QComboBox::activated),
                this, [this](int) { restoreEmulatorFocus(); });
    }
    if (m_mediaPeripheralsDock) {
        const QList<QComboBox*> combos = m_mediaPeripheralsDock->findChildren<QComboBox*>();
        for (QComboBox *cb : combos) {
            connect(cb, QOverload<int>::of(&QComboBox::activated),
                    this, [this](int) { restoreEmulatorFocus(); });
        }
    }
}

bool MainWindow::widgetIsUnderChrome(const QWidget *w) const
{
    if (!w) {
        return false;
    }
    if (m_toolBar && m_toolBar->isAncestorOf(w)) {
        return true;
    }
    if (m_mediaPeripheralsDock && m_mediaPeripheralsDock->isAncestorOf(w)) {
        return true;
    }
    if (m_debuggerWidget && m_debuggerWidget->isAncestorOf(w)) {
        return true;
    }
    return false;
}

bool MainWindow::shouldSuppressChromeFocusRestore(const QWidget *w, QEvent::Type type) const
{
    if (!w) {
        return true;
    }
    if (type == QEvent::Wheel) {
        for (const QWidget *x = w; x; x = x->parentWidget()) {
            if (qobject_cast<const QAbstractScrollArea*>(x)) {
                return true;
            }
        }
    }
    for (const QWidget *x = w; x; x = x->parentWidget()) {
        if (qobject_cast<const QComboBox*>(x)) {
            return true;
        }
        if (qobject_cast<const QLineEdit*>(x)) {
            return true;
        }
        if (const auto *pte = qobject_cast<const QPlainTextEdit*>(x)) {
            if (!pte->isReadOnly()) {
                return true;
            }
        }
        if (const auto *te = qobject_cast<const QTextEdit*>(x)) {
            if (!te->isReadOnly()) {
                return true;
            }
        }
    }
    return false;
}

void MainWindow::createMenus()
{
    // File menu
    QMenu* fileMenu = menuBar()->addMenu("&File");

    m_loadRomAction = new QAction("&Load File...", this);
    m_loadRomAction->setShortcut(QKeySequence::Open);
    connect(m_loadRomAction, &QAction::triggered, this, &MainWindow::loadRom);
    fileMenu->addAction(m_loadRomAction);

    fileMenu->addSeparator();

    m_coldBootAction = new QAction("&Cold Reset", this);
    connect(m_coldBootAction, &QAction::triggered, this, &MainWindow::coldBoot);
    fileMenu->addAction(m_coldBootAction);

    m_warmBootAction = new QAction("&Warm Reset", this);
    connect(m_warmBootAction, &QAction::triggered, this, &MainWindow::warmBoot);
    fileMenu->addAction(m_warmBootAction);

    fileMenu->addSeparator();

    m_pauseAction = new QAction("&Pause", this);
    m_pauseAction->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_P));
    m_pauseAction->setCheckable(true);
    connect(m_pauseAction, &QAction::triggered, this, &MainWindow::togglePause);
    fileMenu->addAction(m_pauseAction);

    fileMenu->addSeparator();

    m_exitAction = new QAction("E&xit", this);
    m_exitAction->setShortcut(QKeySequence::Quit);
    connect(m_exitAction, &QAction::triggered, this, &QWidget::close);
    fileMenu->addAction(m_exitAction);

    // Edit menu
    QMenu* editMenu = menuBar()->addMenu("&Edit");

    m_pasteAction = new QAction("&Paste Text", this);
    m_pasteAction->setShortcut(QKeySequence::Paste);
    m_pasteAction->setToolTip("Paste clipboard text into emulator (Ctrl+V)");
    connect(m_pasteAction, &QAction::triggered, this, &MainWindow::pasteText);
    editMenu->addAction(m_pasteAction);

    // System menu
    QMenu* systemMenu = menuBar()->addMenu("&System");

    // Special Keys submenu
    QMenu* specialKeysMenu = systemMenu->addMenu("Special &Keys");

    m_specialOptionAction = new QAction("&OPTION (F4)", this);
    connect(m_specialOptionAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F4, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F4, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialOptionAction);

    m_specialSelectAction = new QAction("&SELECT (F3)", this);
    connect(m_specialSelectAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F3, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F3, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialSelectAction);

    m_specialStartAction = new QAction("S&TART (F2)", this);
    connect(m_specialStartAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F2, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F2, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialStartAction);

    m_specialBreakAction = new QAction("&BREAK (F7)", this);
    connect(m_specialBreakAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F7, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F7, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialBreakAction);

    m_specialInsertAction = new QAction("&INSERT (Ins)", this);
    connect(m_specialInsertAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_Insert, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_Insert, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialInsertAction);

    m_specialPauseAction = new QAction("&PAUSE (Ctrl+P)", this);
    connect(m_specialPauseAction, &QAction::triggered, this, &MainWindow::togglePause);
    specialKeysMenu->addAction(m_specialPauseAction);

    m_specialClearAction = new QAction("&CLEAR (F8)", this);
    connect(m_specialClearAction, &QAction::triggered, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F8, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F8, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });
    specialKeysMenu->addAction(m_specialClearAction);

    systemMenu->addSeparator();

    m_basicAction = new QAction("Enable &BASIC", this);
    m_basicAction->setCheckable(true);
    m_basicAction->setChecked(m_emulator->isBasicEnabled());
    connect(m_basicAction, &QAction::toggled, this, &MainWindow::toggleBasic);
    systemMenu->addAction(m_basicAction);

    m_altirraOSAction = new QAction("Use &Altirra OS", this);
    m_altirraOSAction->setCheckable(true);
    m_altirraOSAction->setChecked(m_emulator->isAltirraOSEnabled());
    connect(m_altirraOSAction, &QAction::toggled, this, &MainWindow::toggleAltirraOS);
    systemMenu->addAction(m_altirraOSAction);

    m_altirraBASICAction = new QAction("Use Altirra &BASIC", this);
    m_altirraBASICAction->setCheckable(true);
    m_altirraBASICAction->setChecked(m_emulator->isAltirraBASICEnabled());
    connect(m_altirraBASICAction, &QAction::toggled, this, &MainWindow::toggleAltirraBASIC);
    systemMenu->addAction(m_altirraBASICAction);

    systemMenu->addSeparator();

    // State save/load actions
    m_quickSaveStateAction = new QAction("&Quick Save State", this);
    m_quickSaveStateAction->setShortcut(QKeySequence(Qt::SHIFT + Qt::Key_F5));
    m_quickSaveStateAction->setToolTip("Quick save current state (Shift+F5)");
    connect(m_quickSaveStateAction, &QAction::triggered, this, &MainWindow::quickSaveState);
    systemMenu->addAction(m_quickSaveStateAction);

    m_quickLoadStateAction = new QAction("Quick &Load State", this);
    m_quickLoadStateAction->setShortcut(QKeySequence(Qt::SHIFT + Qt::Key_F9));
    m_quickLoadStateAction->setToolTip("Quick load saved state (Shift+F9)");
    connect(m_quickLoadStateAction, &QAction::triggered, this, &MainWindow::quickLoadState);
    systemMenu->addAction(m_quickLoadStateAction);

    systemMenu->addSeparator();

    m_saveStateAction = new QAction("Save State...", this);
    m_saveStateAction->setToolTip("Save current state to file");
    connect(m_saveStateAction, &QAction::triggered, this, &MainWindow::saveState);
    systemMenu->addAction(m_saveStateAction);

    m_loadStateAction = new QAction("Load State...", this);
    m_loadStateAction->setToolTip("Load state from file");
    connect(m_loadStateAction, &QAction::triggered, this, &MainWindow::loadState);
    systemMenu->addAction(m_loadStateAction);

    systemMenu->addSeparator();

#ifdef Q_OS_MACOS
    // On macOS, use "Preferences" to match platform conventions
    m_settingsAction = new QAction("&Preferences...", this);
    m_settingsAction->setShortcut(QKeySequence::Preferences);
#else
    // On other platforms, use "Settings"
    m_settingsAction = new QAction("&Settings...", this);
    m_settingsAction->setShortcut(QKeySequence::Preferences);
#endif
    connect(m_settingsAction, &QAction::triggered, this, &MainWindow::showSettings);
    systemMenu->addAction(m_settingsAction);

    // View menu
    QMenu* viewMenu = menuBar()->addMenu("&View");

    m_fullscreenAction = new QAction("&Fullscreen", this);
#ifdef Q_OS_MACOS
    // Stay in View menu only; avoid Qt/macOS duplicating into Window alongside "Enter Full Screen"
    m_fullscreenAction->setMenuRole(QAction::NoRole);
    m_fullscreenAction->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_Return));
    m_fullscreenAction->setToolTip("Toggle fullscreen mode (Cmd+Enter)");
#else
    m_fullscreenAction->setShortcut(Qt::Key_F11);
    m_fullscreenAction->setToolTip("Toggle fullscreen mode (F11)");
#endif
    m_fullscreenAction->setCheckable(true);
    connect(m_fullscreenAction, &QAction::triggered, this, &MainWindow::toggleFullscreen);
    viewMenu->addAction(m_fullscreenAction);

    viewMenu->addSeparator();

    m_debuggerAction = new QAction("&Debugger", this);
    m_debuggerAction->setShortcut(QKeySequence(Qt::Key_F12));
    m_debuggerAction->setToolTip("Toggle debugger panel (F12)");
    m_debuggerAction->setCheckable(true);
    connect(m_debuggerAction, &QAction::triggered, this, &MainWindow::toggleDebugger);
    viewMenu->addAction(m_debuggerAction);

    // Tools menu
    QMenu* toolsMenu = menuBar()->addMenu("&Tools");

    m_tcpServerAction = new QAction("&TCP Server", this);
    m_tcpServerAction->setToolTip("Start/stop TCP server for remote control (port configurable in settings)");
    m_tcpServerAction->setCheckable(true);
    connect(m_tcpServerAction, &QAction::triggered, this, &MainWindow::toggleTCPServer);
    toolsMenu->addAction(m_tcpServerAction);

    // Help menu
    QMenu* helpMenu = menuBar()->addMenu("&Help");

    m_aboutAction = new QAction("&About", this);
    connect(m_aboutAction, &QAction::triggered, this, &MainWindow::showAbout);
    helpMenu->addAction(m_aboutAction);
}

void MainWindow::createToolBar()
{
    m_toolBar = addToolBar("Main Toolbar");
    m_toolBar->setMovable(false);
    m_toolBar->setToolButtonStyle(Qt::ToolButtonTextUnderIcon);
    m_toolBar->setIconSize(QSize(32, 32));

    // Set toolbar background color
    // Don't set a specific background color - let the system theme handle it
    // m_toolBar->setStyleSheet("QToolBar { background-color: rgb(220, 216, 207); }");

    // Increase toolbar height to accommodate multiple controls
    m_toolBar->setMinimumHeight(70);

    // Create joystick configuration section
    createJoystickToolbarSection();

    // Add separator between joystick and audio sections
    QFrame* separator = new QFrame();
    separator->setFrameShape(QFrame::VLine);
    separator->setFrameShadow(QFrame::Sunken);
    separator->setStyleSheet("margin: 2px;");
    m_toolBar->addWidget(separator);

    // Create audio configuration section
    createAudioToolbarSection();

    // Add divider
    separator = new QFrame();
    separator->setFrameShape(QFrame::VLine);
    separator->setFrameShadow(QFrame::Sunken);
    m_toolBar->addWidget(separator);

    // Create profile configuration section
    createProfileToolbarSection();

    // Add divider
    separator = new QFrame();
    separator->setFrameShape(QFrame::VLine);
    separator->setFrameShadow(QFrame::Sunken);
    m_toolBar->addWidget(separator);

    // Add spacer to push console/system buttons and logo to the right
    QWidget* spacer = new QWidget();
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_toolBar->addWidget(spacer);

    // Reset icons removed - functionality moved to console-style buttons
}

void MainWindow::createJoystickToolbarSection()
{
    // Create joystick configuration container
    QWidget* joystickContainer = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(joystickContainer);
    mainLayout->setContentsMargins(4, 0, 4, 2); 
    mainLayout->setSpacing(3); 

    // Title label
    QLabel* titleLabel = new QLabel("🕹️ Joystick");
    titleLabel->setStyleSheet("font-weight: bold; font-size: 10px;");
    titleLabel->setAlignment(Qt::AlignCenter);
    mainLayout->addWidget(titleLabel);

    // Controls container
    QWidget* controlsWidget = new QWidget();
    QHBoxLayout* controlsLayout = new QHBoxLayout(controlsWidget);
    controlsLayout->setContentsMargins(0, 0, 0, 0);
    controlsLayout->setSpacing(6);

    // Left column: enable checkboxes
    QWidget* leftColumn = new QWidget();
    QVBoxLayout* leftLayout = new QVBoxLayout(leftColumn);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(2); // Increased spacing from 1 to 2

    m_joystickEnabledCheck = new QCheckBox("Enable");
    m_joystickEnabledCheck->setStyleSheet("font-size: 10px;");
    m_joystickEnabledCheck->setToolTip("Enable joystick support");
    leftLayout->addWidget(m_joystickEnabledCheck);

    m_kbdJoy0Check = new QCheckBox("Kbd J1");
    m_kbdJoy0Check->setStyleSheet("font-size: 10px;");
    m_kbdJoy0Check->setToolTip("Enable keyboard joystick 1");
    leftLayout->addWidget(m_kbdJoy0Check);

    m_kbdJoy1Check = new QCheckBox("Kbd J2");
    m_kbdJoy1Check->setStyleSheet("font-size: 10px;");
    m_kbdJoy1Check->setToolTip("Enable keyboard joystick 2");
    leftLayout->addWidget(m_kbdJoy1Check);

    controlsLayout->addWidget(leftColumn);

    // Vertical separator
    QFrame* separator = new QFrame();
    separator->setFrameShape(QFrame::VLine);
    separator->setFrameShadow(QFrame::Sunken);
    // Let system theme handle separator color
    // separator->setStyleSheet("color: #ccc;");
    controlsLayout->addWidget(separator);

    // Right column: compact swap widget
    m_joystickSwapWidget = new JoystickSwapWidget(this, true); // Compact mode
    m_joystickSwapWidget->setMaximumWidth(25);
    controlsLayout->addWidget(m_joystickSwapWidget);

    mainLayout->addWidget(controlsWidget);

    // Connect signals for immediate updates
    connect(m_joystickEnabledCheck, &QCheckBox::toggled, this, [this](bool checked) {
        QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
        settings.setValue(QStringLiteral("input/joystickEnabled"), checked);
        settings.sync(); // Force immediate write
        updateCurrentProfile([checked](ConfigurationProfile& p) { p.joystickEnabled = checked; });

        qDebug() << "=== JOYSTICK CHECKBOX TOGGLED ===";
        qDebug() << "New value:" << checked;
        qDebug() << "Saved to settings and synced";

        const QString dev1 = settings.value(QStringLiteral("input/joystick1Device"), QStringLiteral("keyboard")).toString();
        const QString dev2 = settings.value(QStringLiteral("input/joystick2Device"), QStringLiteral("keyboard")).toString();
        m_kbdJoy0Check->setEnabled(checked && dev1 == QStringLiteral("keyboard"));
        m_kbdJoy1Check->setEnabled(checked && dev2 == QStringLiteral("keyboard"));
        m_joystickSwapWidget->setEnabled(checked);

        syncEmulatorJoystickFromQSettings();

        qDebug() << "Joystick enabled changed to:" << checked;

        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    connect(m_kbdJoy0Check, &QCheckBox::toggled, this, [this](bool checked) {
        QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
        settings.setValue(QStringLiteral("input/kbdJoy0Enabled"), checked);
        updateCurrentProfile([checked](ConfigurationProfile& p) { p.kbdJoy0Enabled = checked; });
        syncEmulatorJoystickFromQSettings();
        qDebug() << "Keyboard Joy0 changed to:" << checked;

        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    connect(m_kbdJoy1Check, &QCheckBox::toggled, this, [this](bool checked) {
        QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
        settings.setValue(QStringLiteral("input/kbdJoy1Enabled"), checked);
        updateCurrentProfile([checked](ConfigurationProfile& p) { p.kbdJoy1Enabled = checked; });
        syncEmulatorJoystickFromQSettings();
        qDebug() << "Keyboard Joy1 changed to:" << checked;

        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    connect(m_joystickSwapWidget, &JoystickSwapWidget::toggled, this, [this](bool swapped) {
        QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
        settings.setValue(QStringLiteral("input/swapJoysticks"), swapped);
        updateCurrentProfile([swapped](ConfigurationProfile& p) { p.swapJoysticks = swapped; });
        syncEmulatorJoystickFromQSettings();
        qDebug() << "Joystick swap changed to:" << swapped;

        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    // Add to toolbar
    m_toolBar->addWidget(joystickContainer);

    // Load initial toolbar state (full apply happens after worker starts in loadInitialSettings)
    QSettings joySettings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
    JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(joySettings);
    m_joystickEnabledCheck->setChecked(sn.master);
    const bool port0Kb = (sn.device1 == QStringLiteral("keyboard"));
    const bool port1Kb = (sn.device2 == QStringLiteral("keyboard"));
    m_kbdJoy0Check->setEnabled(sn.master && port0Kb);
    m_kbdJoy1Check->setEnabled(sn.master && port1Kb);
    m_joystickSwapWidget->setEnabled(sn.master);
    m_kbdJoy0Check->setChecked(port0Kb && joySettings.value(QStringLiteral("input/kbdJoy0Enabled"), false).toBool());
    m_kbdJoy1Check->setChecked(port1Kb && joySettings.value(QStringLiteral("input/kbdJoy1Enabled"), false).toBool());
    m_joystickSwapWidget->setSwapped(sn.swap);

    // Show the effective key bindings in the tooltips (customizable in Settings -> Input)
    updateKbdJoyKeyLabels();
}

void MainWindow::createAudioToolbarSection()
{
    // Create audio configuration container
    QWidget* audioContainer = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(audioContainer);
    mainLayout->setContentsMargins(4, 2, 4, 2);
    mainLayout->setSpacing(2);

    // Title label
    QLabel* titleLabel = new QLabel("🔊 Audio");
    titleLabel->setStyleSheet("font-weight: bold; font-size: 10px;");
    titleLabel->setAlignment(Qt::AlignCenter);
    mainLayout->addWidget(titleLabel);

    // Volume control container
    QWidget* volumeWidget = new QWidget();
    QVBoxLayout* volumeLayout = new QVBoxLayout(volumeWidget);
    volumeLayout->setContentsMargins(0, 0, 0, 0);
    volumeLayout->setSpacing(2);
    volumeLayout->setAlignment(Qt::AlignCenter);

    // Volume knob
    m_volumeKnob = new VolumeKnob();
    m_volumeKnob->setRange(0, 100);
    m_volumeKnob->setValue(75);
    volumeLayout->addWidget(m_volumeKnob, 0, Qt::AlignCenter);

    // Volume percentage label
    QLabel* volumePercentLabel = new QLabel("75%");
    volumePercentLabel->setStyleSheet("font-size: 9px; min-width: 25px;");
    volumePercentLabel->setAlignment(Qt::AlignCenter);
    volumeLayout->addWidget(volumePercentLabel);

    mainLayout->addWidget(volumeWidget);

    // Dragging the knob emits many values; write the profile once it settles.
    QTimer* volumeProfileTimer = new QTimer(this);
    volumeProfileTimer->setSingleShot(true);
    volumeProfileTimer->setInterval(500);
    connect(volumeProfileTimer, &QTimer::timeout, this, [this]() {
        const int volume = m_volumeKnob->value();
        updateCurrentProfile([volume](ConfigurationProfile& p) { p.audioVolume = volume; });
    });

    // Connect signals for immediate updates
    connect(m_volumeKnob, &VolumeKnob::valueChanged, this, [this, volumePercentLabel, volumeProfileTimer](int value) {
        QSettings settings;
        settings.setValue("audio/volume", value);
        volumeProfileTimer->start();
        if (m_emulator) {
            m_emulator->setVolume(value / 100.0);
        }
        volumePercentLabel->setText(QString("%1%").arg(value));
        qDebug() << "Volume changed to:" << value;

        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    // Add to toolbar
    m_toolBar->addWidget(audioContainer);

    // Load initial settings
    QSettings settings;
    int volume = settings.value("audio/volume", 75).toInt();
    m_volumeKnob->setValue(volume);
    volumePercentLabel->setText(QString("%1%").arg(volume));

    // Audio is always enabled when there's a volume knob
    if (m_emulator) {
        m_emulator->enableAudio(true);
    }
}

void MainWindow::createProfileToolbarSection()
{
    // Create profile configuration container
    QWidget* profileContainer = new QWidget(this);
    QVBoxLayout* mainLayout = new QVBoxLayout(profileContainer);
    mainLayout->setContentsMargins(4, 0, 4, 2);
    mainLayout->setSpacing(0);  // Reduce spacing between label and controls

    // Add centered label at the top
    QLabel* profileLabel = new QLabel("Profile/State");
    profileLabel->setAlignment(Qt::AlignCenter);
    profileLabel->setStyleSheet("font-weight: bold; font-size: 11px;");
    mainLayout->addWidget(profileLabel);

    // Top row: Profile dropdown and load button
    QWidget* topRow = new QWidget();
    QHBoxLayout* topLayout = new QHBoxLayout(topRow);
    topLayout->setContentsMargins(0, 0, 0, 2);  // Add small bottom margin
    topLayout->setSpacing(4);
    topLayout->setAlignment(Qt::AlignVCenter);  // Vertically center align

    m_profileCombo = new QComboBox();
    m_profileCombo->setStyleSheet("font-size: 10px;");
    m_profileCombo->setToolTip("Select configuration profile");
    m_profileCombo->setMinimumWidth(96);  // Wider combo box
    m_profileCombo->setFixedHeight(20);  // Fixed height for consistent alignment
    topLayout->addWidget(m_profileCombo, 0, Qt::AlignVCenter);

    // Add load button to the same row as the profile dropdown
    m_loadProfileButton = new QPushButton("LOAD");

    // Create adaptive button style using system palette colors for dark mode compatibility
    QPalette pal = QApplication::palette();
    QColor buttonColor = pal.color(QPalette::Button);
    QColor windowColor = pal.color(QPalette::Window);

    // Check if we're in dark mode
    bool isDarkMode = windowColor.lightness() < 128;

    // Explicitly set text color based on theme
    QColor buttonTextColor;
    if (isDarkMode) {
        buttonTextColor = QColor(255, 255, 255);  // White text for dark mode
    } else {
        buttonTextColor = QColor(0, 0, 0);  // Black text for light mode
    }

    // Create slightly lighter/darker versions for hover and pressed states
    QColor buttonHoverColor;
    QColor buttonPressedColor;
    QColor borderColor;

    if (isDarkMode) {
        // Dark mode: make hover lighter and pressed even lighter
        buttonHoverColor = buttonColor.lighter(120);
        buttonPressedColor = buttonColor.lighter(140);
        borderColor = buttonColor.lighter(150);
    } else {
        // Light mode: make hover darker and pressed even darker
        buttonHoverColor = buttonColor.darker(110);
        buttonPressedColor = buttonColor.darker(120);
        borderColor = buttonColor.darker(150);
    }

    QString profileButtonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 72px;"  // Increased for longer text
        "    min-height: 16px;"  // Increased from 10px to prevent clipping
        "    max-height: 18px;"  // Increased from 12px
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    m_loadProfileButton->setStyleSheet(profileButtonStyle);
    m_loadProfileButton->setToolTip("Load selected profile");
    topLayout->addWidget(m_loadProfileButton, 0, Qt::AlignVCenter);

    mainLayout->addWidget(topRow);

    // Bottom row: State quick buttons
    QWidget* bottomRow = new QWidget();
    QHBoxLayout* bottomLayout = new QHBoxLayout(bottomRow);
    bottomLayout->setContentsMargins(0, 0, 0, 0);
    bottomLayout->setSpacing(2);

    // Add quick save/load buttons
    m_quickSaveButton = new QPushButton("STATE SAVE");
    m_quickSaveButton->setStyleSheet(profileButtonStyle);  // Use same adaptive style
    m_quickSaveButton->setToolTip("Quick Save State (Shift+F5)");
    bottomLayout->addWidget(m_quickSaveButton);

    m_quickLoadButton = new QPushButton("STATE LOAD");
    m_quickLoadButton->setStyleSheet(profileButtonStyle);  // Use same adaptive style
    m_quickLoadButton->setToolTip("Quick Load State (Shift+F9)");
    bottomLayout->addWidget(m_quickLoadButton);

    mainLayout->addWidget(bottomRow);

    // Initialize profile list
    refreshProfileList();

    // Connect signals
    connect(m_loadProfileButton, &QPushButton::clicked, this, &MainWindow::onLoadProfile);
    connect(m_quickSaveButton, &QPushButton::clicked, this, &MainWindow::quickSaveState);
    connect(m_quickLoadButton, &QPushButton::clicked, this, &MainWindow::quickLoadState);
    connect(m_profileManager, &ConfigurationProfileManager::profileListChanged,
            this, &MainWindow::refreshProfileList);
    connect(m_profileManager, &ConfigurationProfileManager::profileChanged,
            this, &MainWindow::onProfileChanged);

    m_toolBar->addWidget(profileContainer);
}

void MainWindow::createLogoSection()
{
    // Create logo label
    m_logoLabel = new QLabel();

    // Try to load Fujisan logo from multiple paths
    QStringList imagePaths = {
        "./images/fujisanlogo.png",                 // Correct filename in images folder
        "../images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/../images/fujisanlogo.png",
#ifdef Q_OS_MAC
        QApplication::applicationDirPath() + "/../Resources/images/fujisanlogo.png",
#endif
#ifdef Q_OS_LINUX
        "/usr/share/fujisan/images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/../share/images/fujisanlogo.png",
#endif
        "/Users/pgarcia/Downloads/fujisanlogo.png",  // Fallback to Downloads
        ":/images/fujisanlogo.png"
    };

    QPixmap logoPixmap;
    bool logoLoaded = false;

    for (const QString& path : imagePaths) {
        if (logoPixmap.load(path)) {
            logoLoaded = true;
            break;
        }
    }

    if (!logoLoaded) {
        // Create a simple text-based logo as fallback
        m_logoLabel->setText("FUJISAN");
        m_logoLabel->setStyleSheet("font-weight: bold; font-size: 12px; margin: 0 8px;");
        m_logoLabel->setToolTip("Fujisan - Modern Atari Emulator");
    } else {
        // Store original pixmap and update based on theme
        m_logoLabel->setProperty("originalPixmap", logoPixmap);
        updateToolbarLogo();
        m_logoLabel->setToolTip("Fujisan - Modern Atari Emulator");
        m_logoLabel->setContentsMargins(6, 2, 10, 2);
    }

    m_toolBar->addWidget(m_logoLabel);
}

void MainWindow::createStatusBarWidgets()
{
    // Create speed status label
    m_speedStatusLabel = new QLabel();
    m_speedStatusLabel->setStyleSheet("QLabel { padding: 0 10px; }");
    statusBar()->addPermanentWidget(m_speedStatusLabel);

    // Create FujiNet status label
    m_fujinetStatusLabel = new QLabel();
    m_fujinetStatusLabel->setStyleSheet("QLabel { padding: 0 10px; }");
    statusBar()->addPermanentWidget(m_fujinetStatusLabel);

    // Initial update
    updateSpeedStatus();
    updateFujiNetStatus();
}

void MainWindow::createEmulatorWidget()
{
    // Create a container widget for the emulator
    QWidget* centralWidget = new QWidget(this);
    QVBoxLayout* layout = new QVBoxLayout(centralWidget);
    layout->setContentsMargins(0, 0, 0, 0); // Remove margins
    layout->setSpacing(0); // Remove spacing

    m_emulatorWidget = new EmulatorWidget(centralWidget);
    m_emulatorWidget->setEmulator(m_emulator);

    // Make the emulator widget expand to fill all available space
    layout->addWidget(m_emulatorWidget);

    // Fastbasic build panel (one row above status bar; visibility from Settings → Emulator → Fastbasic)
    m_fastbasicBuildPanel = new FastbasicBuildPanel(this, centralWidget);
    layout->addWidget(m_fastbasicBuildPanel);
    QSettings settings("8bitrelics", "Fujisan");
    m_fastbasicBuildPanel->setVisible(settings.value("fastbasic/buildPanelEnabled", false).toBool());

    setCentralWidget(centralWidget);

    // Give the emulator widget focus by default
    m_emulatorWidget->setFocus();
}

void MainWindow::updateSpeedStatus()
{
    if (!m_speedStatusLabel || !m_emulator) {
        return;
    }

    QString speedText;
    int speedPercent = m_emulator->getCurrentEmulationSpeed();

    if (speedPercent == 0) {
        speedText = "Speed: MAX";
    } else if (speedPercent == 50) {
        speedText = "Speed: 0.5x";
    } else {
        int multiplier = speedPercent / 100;
        speedText = QString("Speed: %1x").arg(multiplier);
    }

    m_speedStatusLabel->setText(speedText);

    // Keep the toggle ON-label in sync: show what MAX will do based on host-speed setting
    if (m_speedToggle) {
        QSettings settings("8bitrelics", "Fujisan");
        bool hostSpeed = settings.value("machine/turboMode", false).toBool();
        m_speedToggle->setLabels(hostSpeed ? "MAX" : "10x", "1x");
    }
}

void MainWindow::updateFujiNetStatus()
{
    if (!m_fujinetStatusLabel) {
        return;
    }

    QString statusText;
    if (!m_netSIOEnabled) {
        statusText = "FujiNet: Disabled";
    } else if (m_fujinetService && m_fujinetService->isConnected()) {
        statusText = "FujiNet: Connected";
    } else {
        statusText = "FujiNet: Disconnected";
    }

    m_fujinetStatusLabel->setText(statusText);
}

void MainWindow::createDebugger()
{
    // Create debugger widget
    m_debuggerWidget = new DebuggerWidget(m_emulator, this);

    // Connect debugger to TCP server for remote debugging
    m_tcpServer->setDebuggerWidget(m_debuggerWidget);

    // Create dock widget for debugger
    m_debuggerDock = new QDockWidget("Debugger", this);
    m_debuggerDock->setWidget(m_debuggerWidget);
    m_debuggerDock->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);
    m_debuggerDock->setFeatures(QDockWidget::DockWidgetMovable | QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetFloatable);

    // Add dock widget to right side by default
    addDockWidget(Qt::RightDockWidgetArea, m_debuggerDock);

    // Hide by default
    m_debuggerDock->hide();

    // Connect dock visibility to menu action
    connect(m_debuggerDock, &QDockWidget::visibilityChanged, [this](bool visible) {
        m_debuggerAction->setChecked(visible);
    });
}

void MainWindow::loadRom()
{
    QString fileName = QFileDialog::getOpenFileName(
        this,
        "Load Atari File",
        QString(),
        "Atari Files (*.rom *.bin *.car *.atr *.xex *.exe *.com *.zip);;Cartridge ROMs (*.rom *.bin *.car);;Disk Images (*.atr);;Executables (*.xex *.exe *.com);;Zip Archives (*.zip);;All Files (*)"
    );

    if (ZipMedia::isZipFile(fileName)) {
        fileName = extractMediaFromZip(fileName);
    }

    if (!fileName.isEmpty()) {
        if (m_emulator->loadFile(fileName)) {
            qDebug() << "Successfully loaded:" << fileName;
            statusBar()->showMessage("Loaded: " + fileName, 3000);
        } else {
            QMessageBox::warning(this, "Error", "Failed to load ROM file: " + fileName);
        }
    }

    restoreEmulatorFocus();
}


void MainWindow::coldBoot()
{
    // Cold boot resets only the Atari.  FujiNet-PC manages its own lifecycle via
    // the FujiNet Reset button in the sidebar — pressing Reset restarts FujiNet-PC
    // and sets boot_config=true, so the next cold boot reaches the CONFIG app.
    //
    // The 0xFF suppression inside AtariEmulator::coldBoot() prevents the Atari800
    // core from accidentally restarting FujiNet-PC via the NetSIO cold-reset packet.
    qDebug() << "Cold boot";
    QMetaObject::invokeMethod(m_emulator, "coldBoot", Qt::QueuedConnection);
    statusBar()->showMessage("Cold boot performed", 2000);
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::warmBoot()
{
    QMetaObject::invokeMethod(m_emulator, "warmBoot", Qt::QueuedConnection);
    statusBar()->showMessage("Warm boot performed", 2000);
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::toggleBasic(bool enabled)
{
    // BASIC toggle now works with NetSIO enabled
    // SmartDOS/MyDOS will use the configured BASIC ROM

    m_emulator->setBasicEnabled(enabled);
    QString message = enabled ? "BASIC enabled - restarting..." : "BASIC disabled - restarting...";
    statusBar()->showMessage(message, 3000);

    // Also update the menu checkbox to stay in sync
    m_basicAction->setChecked(enabled);

    // Save to QSettings so it persists
    QSettings settings("8bitrelics", "Fujisan");
    settings.setValue("machine/basicEnabled", enabled);
    updateCurrentProfile([enabled](ConfigurationProfile& p) { p.basicEnabled = enabled; });

    // Delay restart to allow toggle switch animation to complete (150ms animation + 50ms buffer)
    QTimer::singleShot(200, this, [this]() {
        restartEmulator();
        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });
}

void MainWindow::toggleAltirraOS(bool enabled)
{
    m_emulator->setAltirraOSEnabled(enabled);
    QString message = enabled ? "Altirra OS enabled - restarting..." : "Original Atari OS enabled - restarting...";
    statusBar()->showMessage(message, 3000);
    restartEmulator();
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::toggleAltirraBASIC(bool enabled)
{
    m_emulator->setAltirraBASICEnabled(enabled);
    QString message = enabled ? "Altirra BASIC enabled - restarting..." : "Original Atari BASIC enabled - restarting...";
    statusBar()->showMessage(message, 3000);
    restartEmulator();
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::onMachineTypeChanged(int index)
{
    QString machineType;
    QString message;

    switch (index) {
        case 0: // Atari 400/800
            machineType = "-atari";
            message = "Machine set to Atari 400/800 - restarting...";
            break;
        case 1: // Atari 1200XL
            machineType = "-1200";
            message = "Machine set to Atari 1200XL - restarting...";
            break;
        case 2: // Atari 800XL (default)
            machineType = "-xl";
            message = "Machine set to Atari 800XL - restarting...";
            break;
        case 3: // Atari 130XE
            machineType = "-xe";
            message = "Machine set to Atari 130XE - restarting...";
            break;
        case 4: // Atari 320XE (Compy-Shop)
            machineType = "-320xe";
            message = "Machine set to Atari 320XE (Compy-Shop) - restarting...";
            break;
        case 5: // Atari 320XE (Rambo XL)
            machineType = "-rambo";
            message = "Machine set to Atari 320XE (Rambo XL) - restarting...";
            break;
        case 6: // Atari 576XE
            machineType = "-576xe";
            message = "Machine set to Atari 576XE - restarting...";
            break;
        case 7: // Atari 1088XE
            machineType = "-1088xe";
            message = "Machine set to Atari 1088XE - restarting...";
            break;
        case 8: // Atari XEGS
            machineType = "-xegs";
            message = "Machine set to Atari XEGS - restarting...";
            break;
        case 9: // Atari 5200
            machineType = "-5200";
            message = "Machine set to Atari 5200 - restarting...";
            break;
        default:
            return;
    }

    m_emulator->setMachineType(machineType);

    // Save to settings so it persists across restarts
    QSettings settings("8bitrelics", "Fujisan");
    settings.setValue("machine/type", machineType);
    updateCurrentProfile([&](ConfigurationProfile& p) { p.machineType = machineType; });

    statusBar()->showMessage(message, 3000);
    restartEmulator();
}

void MainWindow::restartEmulator()
{
    qDebug() << "=== RESTART EMULATOR START ===";
    qDebug() << "FujiNet-PC process running:" << (m_fujinetProcessManager && m_fujinetProcessManager->isRunning());

    // Shut down cleanly on the emulator thread (blocks until the current frame
    // and any netsio wait complete, then stops the frame timer and calls
    // libatari800_exit).
    // If the emulator thread is not yet running (e.g. this is called during
    // startup before moveToThread completes), fall back to a direct call to
    // avoid a BlockingQueuedConnection deadlock.
    if (m_emulatorThread && m_emulatorThread->isRunning()) {
        QMetaObject::invokeMethod(m_emulator, "shutdown", Qt::BlockingQueuedConnection);
    } else {
        m_emulator->shutdown();
    }

    // Load display and artifact settings from preferences
    QSettings settings("8bitrelics", "Fujisan");
    QString artifactMode = settings.value("video/artifacting", "none").toString();

    // Load display settings - use "full" by default to avoid cropping
    QString horizontalArea = settings.value("video/horizontalArea", "full").toString();
    QString verticalArea = settings.value("video/verticalArea", "full").toString();
    int horizontalShift = settings.value("video/horizontalShift", 0).toInt();
    int verticalShift = settings.value("video/verticalShift", 0).toInt();
    QString fitScreen = settings.value("video/fitScreen", "both").toString();
    bool show80Column = settings.value("video/show80Column", false).toBool();
    bool vSyncEnabled = settings.value("video/vSyncEnabled", false).toBool();

    qDebug() << "Display settings - HArea:" << horizontalArea << "VArea:" << verticalArea
             << "HShift:" << horizontalShift << "VShift:" << verticalShift
             << "Fit:" << fitScreen << "80Col:" << show80Column << "VSync:" << vSyncEnabled;

    JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(settings);

    qDebug() << "=== LOADED JOYSTICK SETTINGS FROM QSETTINGS ===";
    qDebug() << "Main joystick enabled from settings:" << sn.master;
    qDebug() << "Devices:" << sn.device1 << sn.device2;
    qDebug() << "Effective kbd joy:" << sn.effKbd0 << sn.effKbd1;

    // Load special device settings
    bool netSIOEnabled = settings.value("media/netSIOEnabled", false).toBool();
    bool rtimeEnabled = settings.value("media/rtimeEnabled", false).toBool();

    qDebug() << "Applying input settings - KbdJoy0:" << sn.effKbd0 << "KbdJoy1:" << sn.effKbd1 << "Swap:" << sn.swap;
    qDebug() << "Special devices - NetSIO:" << netSIOEnabled << "RTime:" << rtimeEnabled;
    qDebug() << "*** ABOUT TO CALL initializeWithNetSIOConfig with NetSIO:" << netSIOEnabled;

    // Load core machine settings from QSettings (not from emulator object which may be reset after shutdown)
    QString machineType = settings.value("machine/type", "-xl").toString();
    QString videoSystem = settings.value("machine/videoSystem", "-pal").toString();
    bool basicEnabled = settings.value("machine/basicEnabled", true).toBool();

    // Load ROM paths BEFORE initialization
    QString osRomKey = QString("machine/osRom_%1").arg(machineType.mid(1)); // Remove the '-' prefix
    QString osRomPath = settings.value(osRomKey, "").toString();
    QString basicRomPath = settings.value("machine/basicRom", "").toString();

    qDebug() << "Machine settings for restart - Type:" << machineType << "Video:" << videoSystem << "BASIC:" << basicEnabled;
    qDebug() << "ROM paths for restart - OS:" << osRomPath << "BASIC:" << basicRomPath;

    // Load post-init settings here on the main thread before dispatching.
    // speedToggleOn: toolbar MAX toggle state (independent from host-speed setting)
    // turboMode: "Run as fast as possible (Host Speed)" from settings dialog
    bool speedToggleOn = settings.value("machine/speedToggleOn", false).toBool();
    bool turboMode = settings.value("machine/turboMode", false).toBool();
    int speedIndex = settings.value("machine/emulationSpeedIndex", 1).toInt();
    int speedPercentage;
    if (speedToggleOn) {
        speedPercentage = turboMode ? 0 : 1000; // host speed vs 10x
    } else if (speedIndex == 0) {
        speedPercentage = 50;
    } else {
        speedPercentage = speedIndex * 100;
    }

    // Run initialization on the emulator thread.  initializeWithNetSIOConfig() calls
    // requestNextFrame() → m_frameTimer->start(), and QTimer::start() must be called
    // from the thread that owns the timer (the emulator thread after moveToThread).
    // Calling it from the main thread silently does nothing, leaving the emulator frozen.
    bool initSuccess = false;
    auto initFn = [&]() {
        m_emulator->setOSRomPath(osRomPath);
        m_emulator->setBasicRomPath(basicRomPath);
        qDebug() << "Altirra OS enabled:" << m_emulator->isAltirraOSEnabled();
        initSuccess = m_emulator->initializeWithNetSIOConfig(basicEnabled,
                                                             machineType,
                                                             videoSystem,
                                                             artifactMode,
                                                             horizontalArea, verticalArea,
                                                             horizontalShift, verticalShift,
                                                             fitScreen, show80Column, vSyncEnabled,
                                                             sn.effKbd0, sn.effKbd1, sn.swap,
                                                             netSIOEnabled, rtimeEnabled);
        if (initSuccess) {
            m_emulator->applyJoystickInputBundle(sn.master, sn.device1, sn.device2,
                                                 sn.effKbd0, sn.effKbd1, sn.swap,
                                                 sn.preset0, sn.preset1,
                                                 sn.map0, sn.map1);
            m_emulator->setEmulationSpeed(speedPercentage);
        }
    };

    if (m_emulatorThread && m_emulatorThread->isRunning()) {
        QMetaObject::invokeMethod(m_emulator, initFn, Qt::BlockingQueuedConnection);
    } else {
        initFn();
    }

    if (initSuccess) {
        QString message = QString("Emulator restarted: %1 %2 with BASIC %3")
                         .arg(m_emulator->getMachineType())
                         .arg(m_emulator->getVideoSystem())
                         .arg(m_emulator->isBasicEnabled() ? "enabled" : "disabled");
        statusBar()->showMessage(message, 3000);
        qDebug() << message;
        qDebug() << "Applied joystick bundle after restart - KbdEff:" << sn.effKbd0 << sn.effKbd1;

        // Update toolbar to reflect actual BASIC state (may have been auto-disabled for FujiNet)
        updateToolbarFromSettings();

        restoreEmulatorFocus();
    } else {
        QMessageBox::critical(this, "Error", "Failed to restart emulator");
    }
}


void MainWindow::onVideoSystemToggled(bool isPAL)
{
    QString videoSystem;
    if (isPAL) {
        // PAL mode (toggle ON)
        videoSystem = "-pal";
        m_emulator->setVideoSystem(videoSystem);
        statusBar()->showMessage("Video system set to PAL (49.86 fps) - restarting...", 3000);
    } else {
        // NTSC mode (toggle OFF)
        videoSystem = "-ntsc";
        m_emulator->setVideoSystem(videoSystem);
        statusBar()->showMessage("Video system set to NTSC (59.92 fps) - restarting...", 3000);
    }

    // Save to QSettings so it persists
    QSettings settings("8bitrelics", "Fujisan");
    settings.setValue("machine/videoSystem", videoSystem);
    updateCurrentProfile([&](ConfigurationProfile& p) { p.videoSystem = videoSystem; });

    // Delay restart to allow toggle switch animation to complete (150ms animation + 50ms buffer)
    QTimer::singleShot(200, this, [this]() {
        restartEmulator();
        // Restore focus to emulator widget (fixes Windows/Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });
}

void MainWindow::onSpeedToggled(bool isFullSpeed)
{
    QSettings settings("8bitrelics", "Fujisan");

    if (isFullSpeed) {
        // MAX toggle ON: speed depends on the "Run as fast as possible (Host Speed)" setting.
        // If host speed is enabled, run unlimited; otherwise cap at 10x.
        settings.setValue("machine/speedToggleOn", true);
        bool hostSpeed = settings.value("machine/turboMode", false).toBool();
        if (hostSpeed) {
            m_emulator->setEmulationSpeed(0);
            statusBar()->showMessage("Emulation speed set to MAX (unlimited host speed)", 2000);
        } else {
            m_emulator->setEmulationSpeed(1000); // 10x
            statusBar()->showMessage("Emulation speed set to MAX (10x)", 2000);
        }
    } else {
        // Real speed mode (toggle OFF) - restore slider-based speed
        settings.setValue("machine/speedToggleOn", false);
        int speedIndex = settings.value("machine/emulationSpeedIndex", 1).toInt();
        int percentage = (speedIndex == 0) ? 50 : (speedIndex * 100);
        m_emulator->setEmulationSpeed(percentage);
        statusBar()->showMessage("Emulation speed set to Real (authentic Atari speed)", 2000);
    }

    // Restore focus to emulator widget (fixes Windows/Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }

    // Update status bar to reflect new speed
    updateSpeedStatus();
}

void MainWindow::showSettings()
{
    SettingsDialog dialog(m_emulator, m_profileManager,
                         m_fujinetService,
                         this);
    connect(&dialog, &SettingsDialog::settingsChanged, this, &MainWindow::onSettingsChanged);

    // Connect NetSIO enabled change signal for FujiNet-PC process management
    connect(&dialog, &SettingsDialog::netSIOEnabledChanged,
            this, &MainWindow::onNetSIOEnabledChanged);

    // Share FujiNet managers with the dialog to prevent orphaned processes
    // and ensure coordinated lifecycle management
    dialog.setFujiNetManagers(m_fujinetProcessManager, m_fujinetBinaryManager);

    // Connect signal to sync printer state when profile is being saved
    connect(&dialog, &SettingsDialog::syncPrinterStateRequested, this, [this, &dialog]() {
        if (m_mediaPeripheralsDock && m_mediaPeripheralsDock->getPrinterWidget()) {
            auto* printerWidget = m_mediaPeripheralsDock->getPrinterWidget();
            printerWidget->saveSettings();
            dialog.loadSettings();
            qDebug() << "Synced PrinterWidget state for profile saving";
        }
    });

    // Sync current PrinterWidget state to Settings Dialog before showing
    if (m_mediaPeripheralsDock && m_mediaPeripheralsDock->getPrinterWidget()) {
        auto* printerWidget = m_mediaPeripheralsDock->getPrinterWidget();

        // Make sure PrinterWidget saves its current state to QSettings
        printerWidget->saveSettings();

        // Force the dialog to reload settings to get the latest values
        dialog.loadSettings();

        qDebug() << "Synced PrinterWidget state to Settings Dialog";
    }

    connect(&dialog, &SettingsDialog::crtSettingsPreview, this, &MainWindow::applyCrtSettings);

    if (dialog.exec() != QDialog::Accepted) {
        // Drop any live CRT preview and go back to the saved CRT settings
        QSettings settings("8bitrelics", "Fujisan");
        applyCrtSettings(CrtSettings::load(settings));
    }

    // Restore focus to emulator widget after settings dialog closes (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }

    // Update status bar to reflect any speed changes made in settings
    updateSpeedStatus();
}

void MainWindow::onSettingsChanged()
{
    updateToolbarFromSettings();
    loadVideoSettings();

    // Update toolbar profile dropdown to reflect current profile
    if (m_profileCombo && m_profileManager) {
        QString currentProfileName = m_profileManager->getCurrentProfileName();
        int index = m_profileCombo->findText(currentProfileName);

        if (index >= 0) {
            m_profileCombo->blockSignals(true);
            m_profileCombo->setCurrentIndex(index);
            m_profileCombo->blockSignals(false);
        }
    }

    // Reload media settings to sync disk widgets with any changes made in settings dialog
    loadAndApplyMediaSettings();

    // Sync printer settings from QSettings to PrinterWidget
    if (m_mediaPeripheralsDock && m_mediaPeripheralsDock->getPrinterWidget()) {
        QSettings settings;
        bool printerEnabled = settings.value("printer/enabled", false).toBool();
        QString outputFormat = settings.value("printer/outputFormat", "Text").toString();
        QString printerType = settings.value("printer/type", "Generic").toString();

        qDebug() << "Syncing printer settings to widget - Enabled:" << printerEnabled
                 << "Format:" << outputFormat << "Type:" << printerType;

        auto* printerWidget = m_mediaPeripheralsDock->getPrinterWidget();
        printerWidget->setPrinterEnabled(printerEnabled);
        printerWidget->setOutputFormat(outputFormat);
        printerWidget->setPrinterType(printerType);
    }

    // Update Fastbasic build panel visibility
    if (m_fastbasicBuildPanel) {
        QSettings settings("8bitrelics", "Fujisan");
        m_fastbasicBuildPanel->setVisible(settings.value("fastbasic/buildPanelEnabled", false).toBool());
    }

    statusBar()->showMessage("Settings applied and emulator restarted", 3000);
}

void MainWindow::syncEmulatorJoystickFromQSettings()
{
    if (!m_emulator) {
        return;
    }
    QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
    JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(settings);
    if (m_emulatorThread && m_emulatorThread->isRunning()) {
        QMetaObject::invokeMethod(m_emulator, "applyJoystickInputBundle", Qt::BlockingQueuedConnection,
                                  Q_ARG(bool, sn.master),
                                  Q_ARG(QString, sn.device1),
                                  Q_ARG(QString, sn.device2),
                                  Q_ARG(bool, sn.effKbd0),
                                  Q_ARG(bool, sn.effKbd1),
                                  Q_ARG(bool, sn.swap),
                                  Q_ARG(QString, sn.preset0),
                                  Q_ARG(QString, sn.preset1),
                                  Q_ARG(QString, sn.map0),
                                  Q_ARG(QString, sn.map1));
    } else {
        m_emulator->applyJoystickInputBundle(sn.master, sn.device1, sn.device2,
                                             sn.effKbd0, sn.effKbd1, sn.swap,
                                             sn.preset0, sn.preset1,
                                             sn.map0, sn.map1);
    }
}

void MainWindow::updateKbdJoyKeyLabels()
{
    if (!m_kbdJoy0Check || !m_kbdJoy1Check || !m_joystickSwapWidget) {
        return;
    }

    QSettings settings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
    JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(settings);

    auto mapFor = [](const QString& mapStr, const QString& preset) {
        KbdJoy::KeyboardJoystickMap m;
        if (!KbdJoy::decodeMapFromString(mapStr, m)) {
            m = KbdJoy::mapForPreset(preset);
        }
        return m;
    };
    const KbdJoy::KeyboardJoystickMap m0 = mapFor(sn.map0, sn.preset0);
    const KbdJoy::KeyboardJoystickMap m1 = mapFor(sn.map1, sn.preset1);

    auto summary = [](const KbdJoy::KeyboardJoystickMap& m) -> QString {
        return QStringLiteral("%1/%2/%3/%4, Fire: %5")
            .arg(KbdJoy::keyDisplayName(m.up), KbdJoy::keyDisplayName(m.down),
                 KbdJoy::keyDisplayName(m.left), KbdJoy::keyDisplayName(m.right),
                 KbdJoy::keyDisplayName(m.fire));
    };
    m_kbdJoy0Check->setToolTip(QStringLiteral("Enable keyboard joystick 1 (%1)").arg(summary(m0)));
    m_kbdJoy1Check->setToolTip(QStringLiteral("Enable keyboard joystick 2 (%1)").arg(summary(m1)));

    auto lines = [](const KbdJoy::KeyboardJoystickMap& m) -> QStringList {
        return { KbdJoy::keyDisplayName(m.up),
                 QStringLiteral("%1 %2 %3").arg(KbdJoy::keyDisplayName(m.left),
                                               KbdJoy::keyDisplayName(m.down),
                                               KbdJoy::keyDisplayName(m.right)),
                 KbdJoy::keyDisplayName(m.fire) };
    };
    m_joystickSwapWidget->setJoystickKeyLabels(lines(m0), lines(m1));
}

void MainWindow::updateToolbarFromSettings()
{
    // Update machine combo
    QString machineType = m_emulator->getMachineType();
    int machineIndex = 2; // Default to 800XL (updated index)
    if (machineType == "-atari") machineIndex = 0;
    else if (machineType == "-1200") machineIndex = 1;
    else if (machineType == "-xl") machineIndex = 2;
    else if (machineType == "-xe") machineIndex = 3;
    else if (machineType == "-320xe") machineIndex = 4;
    else if (machineType == "-rambo") machineIndex = 5;
    else if (machineType == "-576xe") machineIndex = 6;
    else if (machineType == "-1088xe") machineIndex = 7;
    else if (machineType == "-xegs") machineIndex = 8;
    else if (machineType == "-5200") machineIndex = 9;

    m_machineCombo->blockSignals(true);
    m_machineCombo->setCurrentIndex(machineIndex);
    m_machineCombo->blockSignals(false);

    // Update BASIC toggle
    m_basicToggle->blockSignals(true);
    m_basicToggle->setChecked(m_emulator->isBasicEnabled());
    m_basicToggle->blockSignals(false);

    // Update BASIC toggle enabled/disabled state based on NetSIO
    updateBasicToggleState();

    // Update video toggle (PAL = ON, NTSC = OFF)
    bool isPAL = (m_emulator->getVideoSystem() == "-pal");
    m_videoToggle->blockSignals(true);
    m_videoToggle->setChecked(isPAL);
    m_videoToggle->blockSignals(false);


    // Update speed toggle from settings (speedToggleOn tracks the toolbar MAX toggle state,
    // independently from the "Run as fast as possible (Host Speed)" setting)
    QSettings speedSettings("8bitrelics", "Fujisan");
    bool speedToggleOn = speedSettings.value("machine/speedToggleOn", false).toBool();
    m_speedToggle->blockSignals(true);
    m_speedToggle->setChecked(speedToggleOn);
    m_speedToggle->blockSignals(false);

    // Update menu actions
    m_basicAction->blockSignals(true);
    m_basicAction->setChecked(m_emulator->isBasicEnabled());
    m_basicAction->blockSignals(false);

    m_altirraOSAction->blockSignals(true);
    m_altirraOSAction->setChecked(m_emulator->isAltirraOSEnabled());
    m_altirraOSAction->blockSignals(false);

    m_altirraBASICAction->blockSignals(true);
    m_altirraBASICAction->setChecked(m_emulator->isAltirraBASICEnabled());
    m_altirraBASICAction->blockSignals(false);

    // Video system state is now managed by the toolbar toggle widget only

    // Update audio settings from emulator state
    QSettings settings;
    int volume = settings.value("audio/volume", 75).toInt();

    m_volumeKnob->blockSignals(true);
    m_volumeKnob->setValue(volume);
    m_volumeKnob->blockSignals(false);

    // Audio is always enabled when there's a volume knob
    if (m_emulator) {
        m_emulator->enableAudio(true);
    }

    // Joystick toolbar + emulator (per-port device: Kbd J* only when that port is "keyboard")
    QSettings joySettings(QStringLiteral("8bitrelics"), QStringLiteral("Fujisan"));
    if (m_emulator && m_joystickEnabledCheck && m_kbdJoy0Check && m_kbdJoy1Check && m_joystickSwapWidget) {
        JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(joySettings);
        const bool port0Keyboard = (sn.device1 == QStringLiteral("keyboard"));
        const bool port1Keyboard = (sn.device2 == QStringLiteral("keyboard"));

        m_joystickEnabledCheck->blockSignals(true);
        m_joystickEnabledCheck->setChecked(sn.master);
        m_joystickEnabledCheck->blockSignals(false);

        m_kbdJoy0Check->setEnabled(sn.master && port0Keyboard);
        m_kbdJoy1Check->setEnabled(sn.master && port1Keyboard);
        m_joystickSwapWidget->setEnabled(sn.master);

        m_kbdJoy0Check->blockSignals(true);
        m_kbdJoy0Check->setChecked(port0Keyboard && joySettings.value(QStringLiteral("input/kbdJoy0Enabled"), false).toBool());
        m_kbdJoy0Check->blockSignals(false);

        m_kbdJoy1Check->blockSignals(true);
        m_kbdJoy1Check->setChecked(port1Keyboard && joySettings.value(QStringLiteral("input/kbdJoy1Enabled"), false).toBool());
        m_kbdJoy1Check->blockSignals(false);

        m_joystickSwapWidget->setSwapped(sn.swap);

        updateKbdJoyKeyLabels();

        syncEmulatorJoystickFromQSettings();

        qDebug() << "Applied effective joystick state - MainJoystick:" << sn.master
                 << "Dev1:" << sn.device1 << "Dev2:" << sn.device2
                 << "KbdEff0:" << sn.effKbd0 << "KbdEff1:" << sn.effKbd1 << "Swap:" << sn.swap;
    }

    // Update status bar to reflect current speed settings
    updateSpeedStatus();

    qDebug() << "Toolbar updated - Machine:" << machineType << "BASIC:" << m_emulator->isBasicEnabled()
             << "Video:" << m_emulator->getVideoSystem() << "Volume:" << volume
             << "Joy0:" << (m_emulator ? m_emulator->isKbdJoy0Enabled() : false)
             << "Joy1:" << (m_emulator ? m_emulator->isKbdJoy1Enabled() : false)
             << "Swapped:" << (m_emulator ? m_emulator->isJoysticksSwapped() : false);
}

void MainWindow::updateBasicToggleState()
{
    if (!m_basicToggle || !m_emulator) return;

    // BASIC toggle works normally even with NetSIO enabled
    // SmartDOS/MyDOS use the BASIC ROM configuration
    m_basicToggle->setEnabled(true);

    // Update tooltip based on NetSIO state
    if (m_netSIOEnabled) {
        m_basicToggle->setToolTip("Toggle BASIC mode (SmartDOS/MyDOS will use configured BASIC ROM)");
    } else {
        m_basicToggle->setToolTip("Toggle between BASIC and OS-only modes");
    }

    // Restore actual BASIC state from emulator
    bool basicEnabled = m_emulator->isBasicEnabled();
    m_basicToggle->blockSignals(true);
    m_basicToggle->setChecked(basicEnabled);
    m_basicToggle->blockSignals(false);

    // Also update menu action
    if (m_basicAction) {
        m_basicAction->blockSignals(true);
        m_basicAction->setChecked(basicEnabled);
        m_basicAction->blockSignals(false);
    }

    qDebug() << "BASIC toggle enabled, BASIC state:" << basicEnabled;
}

void MainWindow::updateToolbarLogo()
{
    if (!m_logoLabel) return;

    // Check if we have a logo pixmap stored
    QVariant pixmapVariant = m_logoLabel->property("originalPixmap");
    if (pixmapVariant.isNull()) return;

    QPixmap originalPixmap = pixmapVariant.value<QPixmap>();
    if (originalPixmap.isNull()) return;

    // Scale logo to appropriate toolbar size
    QPixmap scaledLogo = originalPixmap.scaled(QSize(80, 40), Qt::KeepAspectRatio, Qt::SmoothTransformation);

    // Check if we're in dark mode
    QPalette palette = QApplication::palette();
    QColor windowColor = palette.color(QPalette::Window);
    bool isDarkMode = windowColor.lightness() < 128;

    if (isDarkMode) {
        // Invert the logo for dark mode
        QImage img = scaledLogo.toImage();
        img.invertPixels();
        scaledLogo = QPixmap::fromImage(img);
    }

    m_logoLabel->setPixmap(scaledLogo);
}

void MainWindow::updateToolbarButtonStyles()
{
    // Get current palette colors
    QPalette pal = QApplication::palette();
    QColor buttonColor = pal.color(QPalette::Button);
    QColor windowColor = pal.color(QPalette::Window);

    // Check if we're in dark mode
    bool isDarkMode = windowColor.lightness() < 128;

    // Explicitly set text color based on theme
    QColor buttonTextColor;
    if (isDarkMode) {
        buttonTextColor = QColor(255, 255, 255);  // White text for dark mode
    } else {
        buttonTextColor = QColor(0, 0, 0);  // Black text for light mode
    }

    // Create slightly lighter/darker versions for hover and pressed states
    QColor buttonHoverColor;
    QColor buttonPressedColor;
    QColor borderColor;

    if (isDarkMode) {
        // Dark mode: make hover lighter and pressed even lighter
        buttonHoverColor = buttonColor.lighter(120);
        buttonPressedColor = buttonColor.lighter(140);
        borderColor = buttonColor.lighter(150);
    } else {
        // Light mode: make hover darker and pressed even darker
        buttonHoverColor = buttonColor.darker(110);
        buttonPressedColor = buttonColor.darker(120);
        borderColor = buttonColor.darker(150);
    }

    // Create button style for console and system buttons
    QString buttonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 54px;"
        "    min-height: 14px;"
        "    max-height: 16px;"
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    // Apply style to console buttons if they exist
    if (m_startButton) m_startButton->setStyleSheet(buttonStyle);
    if (m_selectButton) m_selectButton->setStyleSheet(buttonStyle);
    if (m_optionButton) m_optionButton->setStyleSheet(buttonStyle);
    if (m_breakButton) m_breakButton->setStyleSheet(buttonStyle);
    if (m_pauseButton) m_pauseButton->setStyleSheet(buttonStyle);
    if (m_insertButton) m_insertButton->setStyleSheet(buttonStyle);
    if (m_clearButton) m_clearButton->setStyleSheet(buttonStyle);

    // Boot buttons (COLD/WARM) use height-unconstrained style since they have setFixedHeight
    QString bootButtonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 54px;"
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    // Apply to other buttons that may exist in the dock
    QList<QPushButton*> allButtons = findChildren<QPushButton*>();
    for (QPushButton* button : allButtons) {
        QString text = button->text();
        if (text == "COLD" || text == "WARM") {
            button->setStyleSheet(bootButtonStyle);
        } else if (text == "INVERSE") {
            button->setStyleSheet(buttonStyle);
        }
    }

    // Create profile button style (slightly wider for longer text)
    QString profileButtonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 72px;"
        "    min-height: 16px;"
        "    max-height: 18px;"
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    // Apply style to profile buttons if they exist
    if (m_loadProfileButton) m_loadProfileButton->setStyleSheet(profileButtonStyle);
    if (m_quickSaveButton) m_quickSaveButton->setStyleSheet(profileButtonStyle);
    if (m_quickLoadButton) m_quickLoadButton->setStyleSheet(profileButtonStyle);
}

void MainWindow::toggleFullscreen()
{
    if (m_isInCustomFullscreen) {
        // Exit fullscreen mode
        exitCustomFullscreen();
    } else {
        // Enter fullscreen mode
        enterCustomFullscreen();
    }
}

void MainWindow::enterCustomFullscreen()
{
    if (m_isInCustomFullscreen || !m_emulatorWidget) return;

    // Create fullscreen widget
    m_fullscreenWidget = new QWidget(nullptr, Qt::Window | Qt::FramelessWindowHint);
    m_fullscreenWidget->setWindowTitle("Fujisan - Fullscreen");
    m_fullscreenWidget->setAttribute(Qt::WA_DeleteOnClose, false);
    m_fullscreenWidget->setStyleSheet("background-color: black;");

    // Create layout for the fullscreen widget
    QVBoxLayout* layout = new QVBoxLayout(m_fullscreenWidget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Create a new EmulatorWidget for fullscreen (don't move the original)
    EmulatorWidget* fullscreenEmulator = new EmulatorWidget(m_fullscreenWidget);
    fullscreenEmulator->setEmulator(m_emulator);
    if (m_emulatorWidget) {
        fullscreenEmulator->setCrtSettings(m_emulatorWidget->crtSettings());
    }
    layout->addWidget(fullscreenEmulator);

    // Show fullscreen
    m_fullscreenWidget->showFullScreen();
    fullscreenEmulator->setFocus();

    // Filter key events on the focused emulator widget (keys go to focus, not the parent window)
    m_fullscreenEmulatorWidget = fullscreenEmulator;
    fullscreenEmulator->installEventFilter(this);

    // Update state
    m_isInCustomFullscreen = true;
    m_fullscreenAction->setChecked(true);

#ifdef Q_OS_MACOS
    statusBar()->showMessage("Fullscreen mode enabled - Press Cmd+Enter to exit", 3000);
#else
    statusBar()->showMessage("Fullscreen mode enabled - Press F11 to exit", 3000);
#endif
}

void MainWindow::exitCustomFullscreen()
{
    if (!m_isInCustomFullscreen || !m_fullscreenWidget) return;

    if (m_fullscreenEmulatorWidget) {
        m_fullscreenEmulatorWidget->removeEventFilter(this);
        m_fullscreenEmulatorWidget = nullptr;
    }

    // Close and delete the fullscreen widget (this also deletes the fullscreen emulator widget)
    m_fullscreenWidget->close();
    delete m_fullscreenWidget;
    m_fullscreenWidget = nullptr;

    // Update state
    m_isInCustomFullscreen = false;
    m_fullscreenAction->setChecked(false);

    // Give focus back to the main emulator widget
    m_emulatorWidget->setFocus();

    statusBar()->showMessage("Fullscreen mode disabled", 2000);
}

void MainWindow::showAbout()
{
#ifdef Q_OS_MACOS
    QString shortcut = "Cmd+Enter";
#else
    QString shortcut = "F11";
#endif

    // Create custom about dialog
    QDialog aboutDialog(this);
    aboutDialog.setWindowTitle("About Fujisan");
    aboutDialog.setFixedSize(500, 400);
    aboutDialog.setModal(true);

    QVBoxLayout* layout = new QVBoxLayout(&aboutDialog);
    layout->setSpacing(15);
    layout->setContentsMargins(20, 20, 20, 20);

    // Logo
    QLabel* logoLabel = new QLabel();

    // Try to load Fujisan logo from multiple paths (same as toolbar)
    QStringList imagePaths = {
        "./images/fujisanlogo.png",
        "../images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/../images/fujisanlogo.png",
#ifdef Q_OS_MAC
        QApplication::applicationDirPath() + "/../Resources/images/fujisanlogo.png",
#endif
#ifdef Q_OS_LINUX
        "/usr/share/fujisan/images/fujisanlogo.png",
        QApplication::applicationDirPath() + "/../share/images/fujisanlogo.png",
#endif
        ":/images/fujisanlogo.png"
    };

    QPixmap logo;
    bool logoLoaded = false;

    for (const QString& path : imagePaths) {
        if (logo.load(path)) {
            logoLoaded = true;
            break;
        }
    }

    if (logoLoaded) {
        // Scale logo to fit nicely in the dialog
        QPixmap scaledLogo = logo.scaled(300, 120, Qt::KeepAspectRatio, Qt::SmoothTransformation);

        // Check if we're in dark mode and invert the logo if needed
        QPalette palette = QApplication::palette();
        QColor windowColor = palette.color(QPalette::Window);
        bool isDarkMode = windowColor.lightness() < 128;

        if (isDarkMode) {
            // Invert the logo for dark mode
            QImage img = scaledLogo.toImage();
            img.invertPixels();
            scaledLogo = QPixmap::fromImage(img);
        }

        logoLabel->setPixmap(scaledLogo);
        logoLabel->setAlignment(Qt::AlignCenter);
    } else {
        logoLabel->setText("FUJISAN");
        logoLabel->setAlignment(Qt::AlignCenter);
        QFont logoFont = logoLabel->font();
        logoFont.setPointSize(24);
        logoFont.setBold(true);
        logoLabel->setFont(logoFont);
    }
    layout->addWidget(logoLabel);

    // Title and version
    QLabel* titleLabel = new QLabel(FUJISAN_FULL_VERSION_STRING);
    titleLabel->setAlignment(Qt::AlignCenter);
    QFont titleFont = titleLabel->font();
    titleFont.setPointSize(14);
    titleFont.setBold(true);
    titleLabel->setFont(titleFont);
    layout->addWidget(titleLabel);

    // Description
    QLabel* descriptionLabel = new QLabel("A modern frontend for the Atari800 emulator");
    descriptionLabel->setAlignment(Qt::AlignCenter);
    descriptionLabel->setWordWrap(true);
    layout->addWidget(descriptionLabel);

    // Credits and copyright
    QLabel* creditsLabel = new QLabel(
        "Built on the Atari800 emulator project\n"
        "Copyright © 2025 Paulo Garcia (8bitrelics.com)\n"
        "Licensed under the MIT License");
    creditsLabel->setAlignment(Qt::AlignCenter);
    QFont creditsFont = creditsLabel->font();
    creditsFont.setPointSize(10);
    creditsLabel->setFont(creditsFont);
    creditsLabel->setStyleSheet("color: #666666;");
    layout->addWidget(creditsLabel);

    // OK button
    QPushButton* okButton = new QPushButton("OK");
    okButton->setDefault(true);
    connect(okButton, &QPushButton::clicked, &aboutDialog, &QDialog::accept);

    QHBoxLayout* buttonLayout = new QHBoxLayout();
    buttonLayout->addStretch();
    buttonLayout->addWidget(okButton);
    buttonLayout->addStretch();
    layout->addLayout(buttonLayout);

    aboutDialog.exec();
}

void MainWindow::createMediaPeripheralsDock()
{
    // Create D1 drive for toolbar first (so we can get its width)
    m_diskDrive1 = new DiskDriveWidget(1, m_emulator, this);

    // Create cartridge widget for toolbar
    m_cartridgeWidget = new CartridgeWidget(m_emulator, this);

    // Create Media & Peripherals dock widget
    m_mediaPeripheralsDock = new MediaPeripheralsDock(m_emulator, this);

    m_mediaPeripheralsDockWidget = new QDockWidget("", this);
    m_mediaPeripheralsDockWidget->setWidget(m_mediaPeripheralsDock);
    m_mediaPeripheralsDockWidget->setAllowedAreas(Qt::LeftDockWidgetArea | Qt::RightDockWidgetArea);
    m_mediaPeripheralsDockWidget->setTitleBarWidget(new QWidget()); // Hide title bar completely

    // Media dock background color removed - using default styling

    // Set dock width back to original size
    // Original: 94px + 30px padding = 124px, reduced by 10px
    int dockWidth = 114;
    m_mediaPeripheralsDockWidget->setMinimumWidth(dockWidth);
    m_mediaPeripheralsDockWidget->setMaximumWidth(dockWidth);
    m_mediaPeripheralsDockWidget->setFeatures(QDockWidget::DockWidgetMovable |
                                              QDockWidget::DockWidgetFloatable |
                                              QDockWidget::DockWidgetClosable);

    // Add dock to left side
    addDockWidget(Qt::LeftDockWidgetArea, m_mediaPeripheralsDockWidget);

    // Initially hidden
    m_mediaPeripheralsDockWidget->hide();

    // Create media dock toggle button
    int buttonWidth = m_diskDrive1->width(); // Matches D1 width (now 20% smaller)
    m_mediaToggleButton = new QPushButton("≡", this);
    m_mediaToggleButton->setToolTip("Show/Hide Media & Peripherals dock");
    m_mediaToggleButton->setFixedSize(buttonWidth, 12);
    m_mediaToggleButton->setCheckable(true);
    m_mediaToggleButton->setStyleSheet(
        "QPushButton {"
        "    margin: 0px;"
        "    padding: 0px;"
        "}"
    );

    // Connect signals
    connect(m_diskDrive1, &DiskDriveWidget::diskInserted, this, &MainWindow::onDiskInserted);
    connect(m_diskDrive1, &DiskDriveWidget::diskEjected, this, &MainWindow::onDiskEjected);
    connect(m_diskDrive1, &DiskDriveWidget::driveStateChanged, this, &MainWindow::onDriveStateChanged);

    // Connect cartridge widget signals
    connect(m_cartridgeWidget, &CartridgeWidget::cartridgeInserted, this, &MainWindow::onCartridgeInserted);
    connect(m_cartridgeWidget, &CartridgeWidget::cartridgeEjected, this, &MainWindow::onCartridgeEjected);

    // Connect emulator widget signals
    connect(m_emulatorWidget, &EmulatorWidget::diskDroppedOnEmulator, this, &MainWindow::onDiskDroppedOnEmulator);
    connect(m_emulatorWidget, &EmulatorWidget::zipDroppedOnEmulator, this, &MainWindow::onZipDroppedOnEmulator);

    // Connect media dock signals
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::diskInserted, this, &MainWindow::onDiskInserted);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::diskEjected, this, &MainWindow::onDiskEjected);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::driveStateChanged, this, &MainWindow::onDriveStateChanged);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::cassetteInserted, this, &MainWindow::onCassetteInserted);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::cassetteEjected, this, &MainWindow::onCassetteEjected);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::cassetteStateChanged, this, &MainWindow::onCassetteStateChanged);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::printerEnabledChanged, this, &MainWindow::onPrinterEnabledChanged);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::printerOutputFormatChanged, this, &MainWindow::onPrinterOutputFormatChanged);
    connect(m_mediaPeripheralsDock, &MediaPeripheralsDock::printerTypeChanged, this, &MainWindow::onPrinterTypeChanged);
    // Note: Cartridge signals connected to toolbar cartridge widget above

    // Connect TCP server signals for GUI integration
    connect(m_tcpServer, &TCPServer::diskInserted, this, &MainWindow::onDiskInserted);
    connect(m_tcpServer, &TCPServer::diskEjected, this, &MainWindow::onDiskEjected);

    // Connect solid LED disk I/O monitoring
    connect(m_emulator, &AtariEmulator::diskIOStart, this, [this](int driveNumber, bool isWriting) {
#ifdef DEBUG_DISK_IO
        qDebug() << "*** MainWindow received diskIOStart signal for D" << driveNumber << ":" << (isWriting ? "WRITE" : "READ") << "***";
#endif
        // Turn LED ON on D1 (toolbar drive)
        if (driveNumber == 1 && m_diskDrive1) {
#ifdef DEBUG_DISK_IO
            qDebug() << "*** Calling turnOn" << (isWriting ? "Write" : "Read") << "LED() for D1 ***";
#endif
            if (isWriting) {
                m_diskDrive1->turnOnWriteLED();
            } else {
                m_diskDrive1->turnOnReadLED();
            }
        }
        // Turn LED ON on D2-D8 (dock drives)
        else if (driveNumber >= 2 && driveNumber <= 8) {
#ifdef DEBUG_DISK_IO
            qDebug() << "*** Looking for dock drive widget D" << driveNumber << "***";
#endif
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
            if (driveWidget) {
#ifdef DEBUG_DISK_IO
                qDebug() << "*** Calling turnOn" << (isWriting ? "Write" : "Read") << "LED() for dock drive D" << driveNumber << "***";
#endif
                if (isWriting) {
                    driveWidget->turnOnWriteLED();
                } else {
                    driveWidget->turnOnReadLED();
                }
            } else {
                qDebug() << "*** ERROR: Could not find dock drive widget for D" << driveNumber << "***";
            }
        }
    });

    connect(m_emulator, &AtariEmulator::diskIOEnd, this, [this](int driveNumber) {
#ifdef DEBUG_DISK_IO
        qDebug() << "*** MainWindow received diskIOEnd signal for D" << driveNumber << ":" << "***";
#endif
        // Turn LED OFF on D1 (toolbar drive)
        if (driveNumber == 1 && m_diskDrive1) {
#ifdef DEBUG_DISK_IO
            qDebug() << "*** Calling turnOffActivityLED() for D1 ***";
#endif
            m_diskDrive1->turnOffActivityLED();
        }
        // Turn LED OFF on D2-D8 (dock drives)
        else if (driveNumber >= 2 && driveNumber <= 8) {
#ifdef DEBUG_DISK_IO
            qDebug() << "*** Looking for dock drive widget D" << driveNumber << "for LED OFF ***";
#endif
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
            if (driveWidget) {
#ifdef DEBUG_DISK_IO
                qDebug() << "*** Calling turnOffActivityLED() for dock drive D" << driveNumber << "***";
#endif
                driveWidget->turnOffActivityLED();
            } else {
#ifdef DEBUG_DISK_IO
                qDebug() << "*** ERROR: Could not find dock drive widget for D" << driveNumber << "for LED OFF ***";
#endif
            }
        }
    });

    // Connect FujiNet disk I/O signals (reuse same handlers as local drives)
    connect(m_fujinetProcessManager, &FujiNetProcessManager::diskIOStart,
            this, [this](int driveNumber, bool isWriting) {
        if (driveNumber == 1 && m_diskDrive1) {
            if (isWriting) {
                m_diskDrive1->turnOnWriteLED();
            } else {
                m_diskDrive1->turnOnReadLED();
            }
        }
        else if (driveNumber >= 2 && driveNumber <= 8) {
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
            if (driveWidget) {
                if (isWriting) {
                    driveWidget->turnOnWriteLED();
                } else {
                    driveWidget->turnOnReadLED();
                }
            }
        }
    });

    connect(m_fujinetProcessManager, &FujiNetProcessManager::diskIOEnd,
            this, [this](int driveNumber) {
        if (driveNumber == 1 && m_diskDrive1) {
            m_diskDrive1->turnOffActivityLED();
        }
        else if (driveNumber >= 2 && driveNumber <= 8) {
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
            if (driveWidget) {
                driveWidget->turnOffActivityLED();
            }
        }
    });

    // Connect FujiNet printer output handling
    connect(m_fujinetService, &FujiNetService::printerOutputReceived,
            this, [this](const QByteArray& data, const QString& contentType) {
        PrinterWidget* printer = m_mediaPeripheralsDock->getPrinterWidget();
        if (printer) {
            printer->showPrintingActivity();
            printer->displayPrinterOutput(data, contentType);
        }
    });

    connect(m_fujinetService, &FujiNetService::printerError,
            this, [this](const QString& error) {
        qWarning() << "FujiNet printer error:" << error;
        statusBar()->showMessage("Printer error: " + error, 3000);
    });

    connect(m_fujinetService, &FujiNetService::printerBusy,
            this, []() {
        qDebug() << "FujiNet printer busy, will retry on next poll";
    });

    connect(m_fujinetService, &FujiNetService::printerBufferCleared,
            this, [this]() {
        qDebug() << "FujiNet printer buffer cleared - resetting deduplication";
        PrinterWidget* printer = m_mediaPeripheralsDock->getPrinterWidget();
        if (printer) {
            printer->resetDeduplicationHash();
        }
    });

    // Connect FujiNet widget signals (Reset, Swap, LED updates)
    if (m_mediaPeripheralsDock) {
        FujiNetWidget* fujinetWidget = m_mediaPeripheralsDock->getFujiNetWidget();
        if (fujinetWidget) {
            // Button actions → MainWindow slots
            connect(fujinetWidget, &FujiNetWidget::resetRequested,
                    this, &MainWindow::resetFujiNet);
            connect(fujinetWidget, &FujiNetWidget::swapRequested,
                    this, &MainWindow::swapFujiNetDisks);

            // FujiNetService health-check → WiFi LED
            connect(m_fujinetService, &FujiNetService::connected,
                    fujinetWidget, &FujiNetWidget::onConnected);
            connect(m_fujinetService, &FujiNetService::disconnected,
                    fujinetWidget, &FujiNetWidget::onDisconnected);

            // FujiNetProcessManager disk I/O → Bus LED
            connect(m_fujinetProcessManager, &FujiNetProcessManager::diskIOStart,
                    fujinetWidget, &FujiNetWidget::onBusActivity);
            connect(m_fujinetProcessManager, &FujiNetProcessManager::diskIOEnd,
                    fujinetWidget, &FujiNetWidget::onBusIdle);
        }
    }

    // Connect printer polling pause/resume signals
    if (m_mediaPeripheralsDock) {
        PrinterWidget* printer = m_mediaPeripheralsDock->getPrinterWidget();
        if (printer) {
            connect(printer, &PrinterWidget::requestPausePrinterPolling,
                    m_fujinetService, &FujiNetService::stopPrinterPolling);
            connect(printer, &PrinterWidget::requestResumePrinterPolling,
                    m_fujinetService, &FujiNetService::startPrinterPolling);
            connect(printer, &PrinterWidget::requestClearPrinterBuffer,
                    m_fujinetService, &FujiNetService::clearPrinterBuffer);
        }
    }

    connect(m_mediaToggleButton, &QPushButton::clicked, this, &MainWindow::toggleMediaDock);

    // Create separate D1 container
    QWidget* d1Container = new QWidget(this);
    QVBoxLayout* d1MainLayout = new QVBoxLayout(d1Container);
    d1MainLayout->setContentsMargins(0, 2, 0, 2);
    d1MainLayout->setSpacing(2);
    d1MainLayout->setAlignment(Qt::AlignCenter);

    QWidget* d1Widget = new QWidget();
    d1Widget->setFixedWidth(104);  // Reduced by 20px
    QHBoxLayout* d1Layout = new QHBoxLayout(d1Widget);
    d1Layout->setContentsMargins(0, 0, 0, 0);
    d1Layout->addWidget(m_diskDrive1, 0, Qt::AlignCenter);

    d1MainLayout->addWidget(d1Widget, 0, Qt::AlignCenter);

    // Add media toggle button to D1 section with same width as section
    m_mediaToggleButton->setFixedWidth(104);
    d1MainLayout->addWidget(m_mediaToggleButton);

    // Create separate cartridge container
    QWidget* cartridgeContainer = new QWidget(this);
    QVBoxLayout* cartridgeMainLayout = new QVBoxLayout(cartridgeContainer);
    cartridgeMainLayout->setContentsMargins(0, 1, 0, 1);
    cartridgeMainLayout->setSpacing(1);
    cartridgeMainLayout->setAlignment(Qt::AlignCenter);

    QWidget* cartridgeWidget = new QWidget();
    cartridgeWidget->setFixedWidth(55);
    QHBoxLayout* cartridgeLayout = new QHBoxLayout(cartridgeWidget);
    cartridgeLayout->setContentsMargins(0, 0, 0, 0);
    cartridgeLayout->addWidget(m_cartridgeWidget, 0, Qt::AlignCenter);

    cartridgeMainLayout->addWidget(cartridgeWidget, 0, Qt::AlignCenter);

    // Create console buttons section
    QWidget* consoleButtonsContainer = new QWidget(this);
    QVBoxLayout* buttonsLayout = new QVBoxLayout(consoleButtonsContainer);
    buttonsLayout->setContentsMargins(2, 2, 2, 2);
    buttonsLayout->setSpacing(1);

    // Create console buttons - wider than tall for compact stacking
    m_startButton = new QPushButton("START", this);
    m_selectButton = new QPushButton("SELECT", this);
    m_optionButton = new QPushButton("OPTION", this);
    m_breakButton = new QPushButton("BREAK", this);

    // Create reset/system buttons section (col 2: INSERT, CLEAR, INVERSE, PAUSE)
    QWidget* systemButtonsContainer = new QWidget(this);
    QVBoxLayout* systemButtonsLayout = new QVBoxLayout(systemButtonsContainer);
    systemButtonsLayout->setContentsMargins(2, 2, 2, 2);
    systemButtonsLayout->setSpacing(1);

    // Create system buttons - same style as console buttons
    QPushButton* coldBootButton = new QPushButton("COLD", this);
    QPushButton* warmBootButton = new QPushButton("WARM", this);
    QPushButton* inverseButton = new QPushButton("INVERSE", this);
    m_pauseButton = new QPushButton("PAUSE", this);
    m_insertButton = new QPushButton("INSERT", this);
    m_clearButton = new QPushButton("CLEAR", this);

    // Create boot buttons section (col 3: COLD, WARM)
    QWidget* bootButtonsContainer = new QWidget(this);
    QVBoxLayout* bootButtonsLayout = new QVBoxLayout(bootButtonsContainer);
    bootButtonsLayout->setContentsMargins(2, 2, 2, 2);
    bootButtonsLayout->setSpacing(1);

    // Style console buttons - use system palette colors for dark mode compatibility
    QPalette pal = QApplication::palette();
    QColor buttonColor = pal.color(QPalette::Button);
    QColor windowColor = pal.color(QPalette::Window);

    // Check if we're in dark mode
    bool isDarkMode = windowColor.lightness() < 128;

    // Explicitly set text color based on theme
    QColor buttonTextColor;
    if (isDarkMode) {
        buttonTextColor = QColor(255, 255, 255);  // White text for dark mode
    } else {
        buttonTextColor = QColor(0, 0, 0);  // Black text for light mode
    }

    // Create slightly lighter/darker versions for hover and pressed states
    QColor buttonHoverColor;
    QColor buttonPressedColor;
    QColor borderColor;

    if (isDarkMode) {
        // Dark mode: make hover lighter and pressed even lighter
        buttonHoverColor = buttonColor.lighter(120);
        buttonPressedColor = buttonColor.lighter(140);
        borderColor = buttonColor.lighter(150);
    } else {
        // Light mode: make hover darker and pressed even darker
        buttonHoverColor = buttonColor.darker(110);
        buttonPressedColor = buttonColor.darker(120);
        borderColor = buttonColor.darker(150);
    }

    QString buttonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 54px;"
        "    min-height: 14px;"
        "    max-height: 16px;"
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    m_startButton->setStyleSheet(buttonStyle);
    m_selectButton->setStyleSheet(buttonStyle);
    m_optionButton->setStyleSheet(buttonStyle);
    m_breakButton->setStyleSheet(buttonStyle);

    // Apply same style to system buttons
    inverseButton->setStyleSheet(buttonStyle);
    m_pauseButton->setStyleSheet(buttonStyle);
    m_insertButton->setStyleSheet(buttonStyle);
    m_clearButton->setStyleSheet(buttonStyle);

    // Boot buttons get the same style but without height constraints (height set via setFixedHeight)
    QString bootButtonStyle = QString(
        "QPushButton {"
        "    font-size: 9px;"
        "    font-weight: bold;"
        "    padding: 2px 4px;"
        "    margin: 0px;"
        "    border: 1px solid %1;"
        "    background-color: %2;"
        "    color: %3;"
        "    min-width: 45px;"
        "    max-width: 54px;"
        "}"
        "QPushButton:hover {"
        "    background-color: %4;"
        "}"
        "QPushButton:pressed {"
        "    background-color: %5;"
        "    border: 1px solid %6;"
        "}").arg(borderColor.name())
            .arg(buttonColor.name())
            .arg(buttonTextColor.name())
            .arg(buttonHoverColor.name())
            .arg(buttonPressedColor.name())
            .arg(borderColor.darker(120).name());

    coldBootButton->setStyleSheet(bootButtonStyle);
    warmBootButton->setStyleSheet(bootButtonStyle);

    // Add tooltips
    m_startButton->setToolTip("START button (F2)");
    m_selectButton->setToolTip("SELECT button (F3)");
    m_optionButton->setToolTip("OPTION button (F4)");
    m_breakButton->setToolTip("BREAK key (F7)");

    // Add tooltips for system buttons
    coldBootButton->setToolTip("Cold boot (complete restart)");
    warmBootButton->setToolTip("Warm boot (soft reset)");
    inverseButton->setToolTip("INVERSE key (video inverse)");
    m_pauseButton->setToolTip("Pause/Resume emulation");
    m_insertButton->setToolTip("INSERT key (Ins)");
    m_clearButton->setToolTip("CLEAR key (F8)");

    // Add buttons to layout (reordered: option, select, start, break)
    buttonsLayout->addWidget(m_optionButton);
    buttonsLayout->addWidget(m_selectButton);
    buttonsLayout->addWidget(m_startButton);
    buttonsLayout->addWidget(m_breakButton);

    // Col 2: INSERT, CLEAR, INVERSE, PAUSE
    systemButtonsLayout->addWidget(m_insertButton);
    systemButtonsLayout->addWidget(m_clearButton);
    systemButtonsLayout->addWidget(inverseButton);
    systemButtonsLayout->addWidget(m_pauseButton);

    // Col 3: COLD, WARM - each spans 2 button heights to match the 4-button columns
    // 2 buttons * 16px max-height + 1px spacing = 33px each
    coldBootButton->setFixedHeight(43);
    warmBootButton->setFixedHeight(43);
    bootButtonsLayout->addWidget(coldBootButton);
    bootButtonsLayout->addWidget(warmBootButton);

    // Connect console button signals - send press event and delay release to allow one frame processing
    connect(m_startButton, &QPushButton::clicked, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F2, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** START button clicked - F2 pressed ***";

        // Delay release by one frame (about 16ms) to let emulator process it
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F2, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
            qDebug() << "*** START button F2 released ***";
        });

        // Restore focus to emulator widget (fixes Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });
    connect(m_selectButton, &QPushButton::clicked, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F3, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** SELECT button clicked - F3 pressed ***";

        // Delay release by one frame
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F3, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
            qDebug() << "*** SELECT button F3 released ***";
        });

        // Restore focus to emulator widget (fixes Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });
    connect(m_optionButton, &QPushButton::pressed, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F4, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** OPTION button pressed - F4 held ***";
    });
    connect(m_optionButton, &QPushButton::released, this, [this]() {
        QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F4, Qt::NoModifier);
        m_emulator->handleKeyRelease(&releaseEvent);
        qDebug() << "*** OPTION button released - F4 released ***";
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });
    connect(m_breakButton, &QPushButton::clicked, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F7, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** BREAK button clicked - F7 pressed ***";

        // Delay release by one frame
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F7, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
            qDebug() << "*** BREAK button F7 released ***";
        });

        // Restore focus to emulator widget (fixes Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    // Connect system button signals
    connect(coldBootButton, &QPushButton::clicked, this, &MainWindow::coldBoot);
    connect(warmBootButton, &QPushButton::clicked, this, &MainWindow::warmBoot);

    // Connect INSERT key
    connect(m_insertButton, &QPushButton::clicked, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_Insert, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** INSERT button clicked ***";
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_Insert, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });

    // Connect CLEAR key (F8)
    connect(m_clearButton, &QPushButton::clicked, this, [this]() {
        QKeyEvent pressEvent(QEvent::KeyPress, Qt::Key_F8, Qt::NoModifier);
        m_emulator->handleKeyPress(&pressEvent);
        qDebug() << "*** CLEAR button clicked - F8 pressed ***";
        QTimer::singleShot(50, [this]() {
            QKeyEvent releaseEvent(QEvent::KeyRelease, Qt::Key_F8, Qt::NoModifier);
            m_emulator->handleKeyRelease(&releaseEvent);
        });
        if (m_emulatorWidget) m_emulatorWidget->setFocus();
    });

    // Connect inverse key - send AKEY_ATARI directly for inverse video toggle
    connect(inverseButton, &QPushButton::clicked, this, [this]() {
        m_emulator->injectAKey(AKEY_ATARI);
        qDebug() << "*** INVERSE button clicked - AKEY_ATARI injected ***";

        // Restore focus to emulator widget (fixes Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
    });

    // Connect pause button
    connect(m_pauseButton, &QPushButton::clicked, this, &MainWindow::togglePause);

    // Create machine controls container (machine dropdown on top, toggles side by side below)
    QWidget* machineControlsContainer = new QWidget(this);
    QVBoxLayout* machineControlsLayout = new QVBoxLayout(machineControlsContainer);
    machineControlsLayout->setContentsMargins(2, 2, 2, 2);
    machineControlsLayout->setSpacing(2);

    // Machine selector on top
    m_machineCombo = new QComboBox();
    m_machineCombo->setIconSize(QSize(32, 20));
    m_machineCombo->setMinimumWidth(180);
    m_machineCombo->setMaximumWidth(180);

    // Create machine icons (same as original createToolBar)
    auto createMachineIcon = [](const QColor& baseColor, const QString& text) -> QIcon {
        QPixmap pixmap(32, 20);
        pixmap.fill(Qt::transparent);
        QPainter painter(&pixmap);
        painter.setRenderHint(QPainter::Antialiasing);

        // Draw computer shape
        painter.setPen(QPen(baseColor.darker(150), 1));
        painter.setBrush(QBrush(baseColor));
        painter.drawRoundedRect(2, 2, 28, 16, 2, 2);

        // Draw screen
        painter.setBrush(QBrush(Qt::black));
        painter.drawRect(4, 4, 12, 8);

        // Draw keyboard area
        painter.setBrush(QBrush(baseColor.darker(120)));
        painter.drawRect(4, 13, 24, 4);

        // Add text label
        painter.setPen(Qt::white);
        QFont font = painter.font();
        font.setPixelSize(6);
        font.setBold(true);
        painter.setFont(font);
        painter.drawText(QRect(18, 4, 12, 8), Qt::AlignCenter, text);

        return QIcon(pixmap);
    };

    // Add machine items
    m_machineCombo->addItem(createMachineIcon(QColor(139, 69, 19), "400"), "Atari 400/800");
    m_machineCombo->addItem(createMachineIcon(QColor(169, 169, 169), "1200"), "Atari 1200XL");
    m_machineCombo->addItem(createMachineIcon(QColor(192, 192, 192), "XL"), "Atari 800XL");
    m_machineCombo->addItem(createMachineIcon(QColor(105, 105, 105), "XE"), "Atari 130XE");
    m_machineCombo->addItem(createMachineIcon(QColor(85, 85, 85), "320C"), "Atari 320XE (Compy-Shop)");
    m_machineCombo->addItem(createMachineIcon(QColor(75, 75, 75), "320R"), "Atari 320XE (Rambo XL)");
    m_machineCombo->addItem(createMachineIcon(QColor(65, 65, 65), "576"), "Atari 576XE");
    m_machineCombo->addItem(createMachineIcon(QColor(55, 55, 55), "1088"), "Atari 1088XE");
    m_machineCombo->addItem(createMachineIcon(QColor(128, 0, 128), "XEGS"), "Atari XEGS");
    m_machineCombo->addItem(createMachineIcon(QColor(70, 130, 180), "5200"), "Atari 5200");

    m_machineCombo->setCurrentIndex(2); // Default to 800XL
    connect(m_machineCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &MainWindow::onMachineTypeChanged);

    machineControlsLayout->addWidget(m_machineCombo);

    // Toggle switches container - BASIC, Video, and Speed side by side under machine selector
    QWidget* togglesContainer = new QWidget();
    QHBoxLayout* togglesLayout = new QHBoxLayout(togglesContainer);
    togglesLayout->setContentsMargins(0, 0, 0, 0);
    togglesLayout->setSpacing(6);

    // Create BASIC toggle container
    QWidget* basicContainer = new QWidget();
    QHBoxLayout* basicLayout = new QHBoxLayout(basicContainer);
    basicLayout->setContentsMargins(0, 0, 0, 0);
    basicLayout->setSpacing(4);

    // QLabel* basicLabel = new QLabel("BASIC:");
    // basicLabel->setMinimumWidth(35);
    m_basicToggle = new ToggleSwitch();
    m_basicToggle->setLabels(" BASIC", "OS");
    m_basicToggle->setChecked(m_emulator->isBasicEnabled());
    m_basicToggle->setEnabled(true); // Explicitly enable the toggle
    connect(m_basicToggle, &ToggleSwitch::toggled, this, &MainWindow::toggleBasic);

    // basicLayout->addWidget(basicLabel);
    basicLayout->addWidget(m_basicToggle);

    // Create video system toggle container
    QWidget* videoContainer = new QWidget();
    QHBoxLayout* videoLayout = new QHBoxLayout(videoContainer);
    videoLayout->setContentsMargins(0, 0, 0, 0);
    videoLayout->setSpacing(4);

    // QLabel* videoLabel = new QLabel("Video:");
    // videoLabel->setMinimumWidth(35);
    m_videoToggle = new ToggleSwitch();
    m_videoToggle->setLabels("PAL", "NTSC");
    m_videoToggle->setColors(QColor(70, 130, 180), QColor(70, 130, 180)); // Steel blue for both states
    m_videoToggle->setChecked(true); // Default to PAL (ON position)
    m_videoToggle->setEnabled(true); // Explicitly enable the toggle
    connect(m_videoToggle, &ToggleSwitch::toggled, this, &MainWindow::onVideoSystemToggled);

    // videoLayout->addWidget(videoLabel);
    videoLayout->addWidget(m_videoToggle);

    // Create speed toggle container
    QWidget* speedContainer = new QWidget();
    QHBoxLayout* speedLayout = new QHBoxLayout(speedContainer);
    speedLayout->setContentsMargins(0, 0, 0, 0);
    speedLayout->setSpacing(4);

    // QLabel* speedLabel = new QLabel("Speed:");
    // speedLabel->setMinimumWidth(35);
    m_speedToggle = new ToggleSwitch();
    {
        QSettings initSettings("8bitrelics", "Fujisan");
        bool hostSpeed = initSettings.value("machine/turboMode", false).toBool();
        m_speedToggle->setLabels(hostSpeed ? "MAX" : "10x", "1x");
    }
    m_speedToggle->setColors(QColor(70, 130, 180), QColor(70, 130, 180)); // Steel blue for both states
    m_speedToggle->setChecked(false); // Default to Real speed (OFF position = authentic Atari speed)
    connect(m_speedToggle, &ToggleSwitch::toggled, this, &MainWindow::onSpeedToggled);

    // speedLayout->addWidget(speedLabel);
    speedLayout->addWidget(m_speedToggle);

    // Add all three toggle switches to the container
    togglesLayout->addWidget(basicContainer);
    togglesLayout->addWidget(videoContainer);
    togglesLayout->addWidget(speedContainer);

    machineControlsLayout->addWidget(togglesContainer);

    // Add to toolbar with separators between each section
    // Order: D1, Cartridge, Machine controls (inserted at beginning)
    m_toolBar->insertWidget(m_toolBar->actions().first(), d1Container);
    m_toolBar->insertSeparator(m_toolBar->actions().at(1));
    m_toolBar->insertWidget(m_toolBar->actions().at(2), cartridgeContainer);
    m_toolBar->insertSeparator(m_toolBar->actions().at(3));
    m_toolBar->insertWidget(m_toolBar->actions().at(4), machineControlsContainer);
    m_toolBar->insertSeparator(m_toolBar->actions().at(5));

    // Find the spacer widget index (it's after joystick, audio, profile sections)
    // Count widgets: joystick(1) + sep(1) + audio(1) + sep(1) + profile(1) + sep(1) + spacer(1) = 7
    // Plus the ones we just inserted: d1(1) + sep(1) + cart(1) + sep(1) + machine(1) + sep(1) = 6
    // Total before spacer = 6, so spacer is at index 6+6 = 12

    // Insert console (col 1), system (col 2), and boot (col 3) buttons after the spacer
    int insertIndex = 12;

    m_toolBar->insertWidget(m_toolBar->actions().at(insertIndex), consoleButtonsContainer);
    m_toolBar->insertSeparator(m_toolBar->actions().at(insertIndex + 1));
    m_toolBar->insertWidget(m_toolBar->actions().at(insertIndex + 2), systemButtonsContainer);
    m_toolBar->insertSeparator(m_toolBar->actions().at(insertIndex + 3));
    m_toolBar->insertWidget(m_toolBar->actions().at(insertIndex + 4), bootButtonsContainer);

    // Add logo at the very end (after console and system buttons)
    QFrame* logoSeparator = new QFrame();
    logoSeparator->setFrameShape(QFrame::VLine);
    logoSeparator->setFrameShadow(QFrame::Sunken);
    m_toolBar->addWidget(logoSeparator);

    createLogoSection();
}

void MainWindow::toggleMediaDock()
{
    if (m_mediaPeripheralsDockWidget->isVisible()) {
        m_mediaPeripheralsDockWidget->hide();
        m_mediaToggleButton->setChecked(false);
    } else {
        m_mediaPeripheralsDockWidget->show();
        m_mediaToggleButton->setChecked(true);
    }
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::onDiskInserted(int driveNumber, const QString& diskPath)
{
    QFileInfo fileInfo(diskPath);

    // Check if we're in FujiNet mode
    qDebug() << "NetSIO enabled:" << m_netSIOEnabled << ", FujiNet connected:" << m_fujinetService->isConnected();
    if (m_netSIOEnabled && m_fujinetService->isConnected()) {
        // FujiNet mode - copy file to SD and mount via API
        qDebug() << "FujiNet mode: copying" << diskPath << "to SD and mounting on D" << driveNumber;

        // Get SD path (with default computation)
        QString sdPath = getFujiNetSDPath();

        if (sdPath.isEmpty()) {
            statusBar()->showMessage("Error: FujiNet binary not found", 5000);
            qWarning() << "Cannot determine FujiNet SD path - binary not found";
            return;
        }

        // Ensure SD directory exists
        QDir sdDir(sdPath);
        if (!sdDir.exists()) {
            if (!sdDir.mkpath(".")) {
                statusBar()->showMessage("Error: Cannot create SD directory", 5000);
                qWarning() << "Failed to create SD directory:" << sdPath;
                return;
            }
        }

        // Show copy progress on the drive widget
        DiskDriveWidget* driveWidget = (driveNumber == 1) ? m_diskDrive1 :
                                        m_mediaPeripheralsDock->getDriveWidget(driveNumber);
        if (driveWidget) {
            driveWidget->showCopyProgress(true);
        }

        // Copy file to SD folder
        QString sdRelativePath = m_fujinetService->copyToSD(diskPath, sdPath);

        if (!sdRelativePath.isEmpty()) {
            // File copied successfully, now mount via FujiNet API
            // deviceSlot = driveNumber - 1 (D1 = slot 0, D2 = slot 1, etc.)
            // host = 0 (SD card - Host1 in config, but 0-indexed in API)
            // mode = false (read-write)
            m_fujinetService->mount(driveNumber - 1, 0, sdRelativePath, false);

            statusBar()->showMessage(QString("Mounting %1 to FujiNet D%2...")
                                    .arg(fileInfo.fileName()).arg(driveNumber), 3000);
        } else {
            // Copy failed
            if (driveWidget) {
                driveWidget->showCopyProgress(false);
            }
            statusBar()->showMessage(QString("Failed to copy disk to FujiNet SD folder"), 5000);
        }

        // Progress indicator will be hidden by mountSuccess/mountFailed signal handlers
        return;
    }

    // Local mode - normal handling
    statusBar()->showMessage(QString("Disk mounted to D%1: %2 - Try typing DIR from BASIC")
                            .arg(driveNumber).arg(fileInfo.fileName()), 5000);
    qDebug() << "Disk inserted in drive" << driveNumber << ":" << diskPath;

    // Save disk insertion to settings
    saveDiskToSettings(driveNumber, diskPath, false); // Assume not read-only for now
}

void MainWindow::onDiskEjected(int driveNumber)
{
    // Check if we're in FujiNet mode
    if (m_netSIOEnabled && m_fujinetService->isConnected()) {
        // FujiNet mode - unmount via API
        qDebug() << "FujiNet mode: unmounting D" << driveNumber;

        // deviceSlot = driveNumber - 1 (D1 = slot 0, D2 = slot 1, etc.)
        m_fujinetService->unmount(driveNumber - 1);

        statusBar()->showMessage(QString("Ejecting disk from FujiNet D%1...").arg(driveNumber), 3000);
        return;
    }

    // Local mode - normal handling
    statusBar()->showMessage(QString("Disk ejected from D%1:").arg(driveNumber), 3000);
    qDebug() << "Disk ejected from drive" << driveNumber;

    // Clear disk from settings
    clearDiskFromSettings(driveNumber);
}

void MainWindow::onDriveStateChanged(int driveNumber, bool enabled)
{
    QString message = QString("Drive D%1: %2").arg(driveNumber).arg(enabled ? "On" : "Off");
    statusBar()->showMessage(message, 2000);
    qDebug() << "Drive" << driveNumber << "state changed to" << (enabled ? "on" : "off");

    // Handle drive state change in emulator core
    if (!enabled) {
        // Disable drive in libatari800 core (dismounts disk and sets status to OFF)
        m_emulator->disableDrive(driveNumber);
        qDebug() << "Drive D" << driveNumber << ": disabled in libatari800 core";
    }

    // Save drive state to settings
    saveDriveStateToSettings(driveNumber, enabled);

    // If NetSIO is enabled, sync the enable/disable state to FujiNet config
    if (m_netSIOEnabled && m_fujinetProcessManager && m_fujinetProcessManager->isRunning()) {
        QString sdPath = getFujiNetSDPath();

        if (!sdPath.isEmpty()) {
            // fnconfig.ini is in the parent directory of the SD folder
            QFileInfo sdInfo(sdPath);
            QString configPath = sdInfo.absolutePath() + "/../fnconfig.ini";

            qDebug() << "Updating FujiNet config at:" << configPath;

            // Update fnconfig.ini [ENABLE] section
            QSettings fnConfig(configPath, QSettings::IniFormat);
            fnConfig.beginGroup("ENABLE");
            fnConfig.setValue(QString("enable_device_slot_%1").arg(driveNumber), enabled ? 1 : 0);
            fnConfig.endGroup();
            fnConfig.sync();

            // Stop drive polling while config change is in progress
            // This prevents FujiNet from overwriting our local state change
            // with its old state before the restart happens
            if (m_fujinetService && m_fujinetService->isConnected()) {
                m_fujinetService->stopDrivePolling();
                qDebug() << "Stopped drive polling during drive state change";
            }

            // Prompt user to restart FujiNet-PC for changes to take effect
            QMessageBox msgBox(this);
            msgBox.setIcon(QMessageBox::Question);
            msgBox.setWindowTitle("FujiNet-PC Restart Required");
            msgBox.setText(QString("Drive D%1 has been %2 in FujiNet configuration.")
                          .arg(driveNumber)
                          .arg(enabled ? "enabled" : "disabled"));
            msgBox.setInformativeText("FujiNet-PC must restart for this change to take effect.\n\nRestart FujiNet-PC now?");
            msgBox.setStandardButtons(QMessageBox::Yes | QMessageBox::No);
            msgBox.setDefaultButton(QMessageBox::Yes);

            if (msgBox.exec() == QMessageBox::Yes) {
                // Set intentional restart flag to suppress disconnect error
                m_fujinetIntentionalRestart = true;

                // Stop FujiNet-PC
                qDebug() << "Stopping FujiNet-PC for config reload...";
                m_fujinetProcessManager->stop();

                // Restart after 1 second delay
                QTimer::singleShot(1000, this, [this]() {
                    qDebug() << "Restarting FujiNet-PC with updated config...";
                    startFujiNetWithSavedSettings();
                });
                // Note: Polling will resume automatically via onFujiNetConnected()
            } else {
                // User clicked "No" - resume polling with current state
                if (m_fujinetService && m_fujinetService->isConnected()) {
                    m_fujinetService->startDrivePolling();
                    qDebug() << "Resumed drive polling after user cancelled restart";
                }
            }
        }
    }
}

void MainWindow::onCassetteInserted(const QString& cassettePath)
{
    QFileInfo fileInfo(cassettePath);
    statusBar()->showMessage(QString("Cassette inserted: %1").arg(fileInfo.fileName()), 3000);
    qDebug() << "Cassette inserted:" << cassettePath;
}

void MainWindow::onCassetteEjected()
{
    statusBar()->showMessage("Cassette ejected", 2000);
    qDebug() << "Cassette ejected";
}

void MainWindow::onCassetteStateChanged(bool enabled)
{
    QString message = QString("Cassette recorder: %1").arg(enabled ? "On" : "Off");
    statusBar()->showMessage(message, 2000);
    qDebug() << "Cassette state changed to" << (enabled ? "on" : "off");
}

void MainWindow::onCartridgeInserted(const QString& cartridgePath)
{
    QFileInfo fileInfo(cartridgePath);
    statusBar()->showMessage(QString("Cartridge loaded: %1").arg(fileInfo.fileName()), 3000);
    qDebug() << "Cartridge inserted:" << cartridgePath;
    // Note: No manual reboot needed - CARTRIDGE_SetTypeAutoReboot handles the reboot
}

void MainWindow::onCartridgeEjected()
{
    statusBar()->showMessage("Cartridge ejected", 2000);
    qDebug() << "Cartridge ejected";
}

void MainWindow::loadInitialSettings()
{
    QSettings settings("8bitrelics", "Fujisan");

    // Fastbasic build panel visibility (panel is created in createEmulatorWidget)
    if (m_fastbasicBuildPanel) {
        m_fastbasicBuildPanel->setVisible(settings.value("fastbasic/buildPanelEnabled", false).toBool());
    }

    // Debug checkbox state vs settings
    if (m_joystickEnabledCheck) {
        qDebug() << "=== JOYSTICK CHECKBOX STATE DURING STARTUP ===";
        qDebug() << "Checkbox visual state:" << m_joystickEnabledCheck->isChecked();
        qDebug() << "Settings value:" << settings.value("input/joystickEnabled", true).toBool();
    }

    // Sync before reading to ensure we get fresh values from disk
    settings.sync();

#ifdef Q_OS_MACOS
    // Force refresh on macOS to avoid cached values
    QSettings::setDefaultFormat(QSettings::NativeFormat);
#endif

    // Load saved settings or use defaults
    QString machineType = settings.value("machine/type", "-xl").toString();
    QString videoSystem = settings.value("machine/videoSystem", "-pal").toString();
    bool basicEnabled = settings.value("machine/basicEnabled", true).toBool();
    bool altirraOSEnabled = settings.value("machine/altirraOS", false).toBool();
    bool altirraBASICEnabled = settings.value("machine/altirraBASIC", false).toBool();

    qDebug() << "MainWindow loading settings - BASIC:" << basicEnabled
             << "Altirra OS:" << altirraOSEnabled
             << "Altirra BASIC:" << altirraBASICEnabled
             << "Settings file:" << settings.fileName();
    bool audioEnabled = settings.value("audio/enabled", true).toBool();
    QString artifactMode = settings.value("video/artifacting", "none").toString();

    // Load display settings for initial setup - use "full" by default to avoid cropping
    QString horizontalArea = settings.value("video/horizontalArea", "full").toString();
    QString verticalArea = settings.value("video/verticalArea", "full").toString();
    int horizontalShift = settings.value("video/horizontalShift", 0).toInt();
    int verticalShift = settings.value("video/verticalShift", 0).toInt();
    QString fitScreen = settings.value("video/fitScreen", "both").toString();
    bool show80Column = settings.value("video/show80Column", false).toBool();
    bool vSyncEnabled = settings.value("video/vSyncEnabled", false).toBool();

    qDebug() << "Loading initial settings - Machine:" << machineType
             << "Video:" << videoSystem << "BASIC:" << basicEnabled << "Artifacts:" << artifactMode;

    JoystickSettingsSnapshot sn = readJoystickSettingsSnapshot(settings);

    qDebug() << "=== LOADED JOYSTICK SETTINGS FROM QSETTINGS ===";
    qDebug() << "Main joystick enabled from settings:" << sn.master;
    qDebug() << "Devices:" << sn.device1 << sn.device2;
    qDebug() << "Effective kbd joy:" << sn.effKbd0 << sn.effKbd1;

    // Load special device settings
    bool netSIOEnabled = settings.value("media/netSIOEnabled", false).toBool();
    bool rtimeEnabled = settings.value("media/rtimeEnabled", false).toBool();

    qDebug() << "Input settings - KbdJoy0:" << sn.effKbd0 << "KbdJoy1:" << sn.effKbd1 << "Swap:" << sn.swap;
    qDebug() << "Special devices - NetSIO:" << netSIOEnabled << "RTime:" << rtimeEnabled;

    // Load ROM paths BEFORE initialization
    QString osRomKey = QString("machine/osRom_%1").arg(machineType.mid(1)); // Remove the '-' prefix
    QString osRomPath = settings.value(osRomKey, "").toString();
    QString basicRomPath = settings.value("machine/basicRom", "").toString();

    // Set emulator settings before initialization
    m_emulator->setAltirraOSEnabled(altirraOSEnabled);
    m_emulator->setAltirraBASICEnabled(altirraBASICEnabled);
    m_emulator->setOSRomPath(osRomPath);
    m_emulator->setBasicRomPath(basicRomPath);
    m_emulator->enableAudio(audioEnabled);

    qDebug() << "ROM paths - OS:" << osRomPath << "BASIC:" << basicRomPath;
    qDebug() << "Altirra OS enabled:" << altirraOSEnabled;
    qDebug() << "Altirra BASIC enabled:" << altirraBASICEnabled;

    // Initialize emulator on the worker thread. initializeWithNetSIOConfig calls
    // requestNextFrame → m_frameTimer->start(), and joystick polling uses QTimer on
    // the same worker thread.
    bool speedToggleOn = settings.value("machine/speedToggleOn", false).toBool();
    bool turboMode = settings.value("machine/turboMode", false).toBool();
    int speedIndex = settings.value("machine/emulationSpeedIndex", 1).toInt();
    int speedPercentage;
    if (speedToggleOn) {
        speedPercentage = turboMode ? 0 : 1000; // host speed vs 10x
    } else if (speedIndex == 0) {
        speedPercentage = 50;
    } else {
        speedPercentage = speedIndex * 100;
    }

    bool initSuccess = false;
    QMetaObject::invokeMethod(m_emulator, [&, this]() {
        initSuccess = m_emulator->initializeWithNetSIOConfig(
            basicEnabled, machineType, videoSystem, artifactMode,
            horizontalArea, verticalArea, horizontalShift, verticalShift,
            fitScreen, show80Column, vSyncEnabled,
            sn.effKbd0, sn.effKbd1, sn.swap,
            netSIOEnabled, rtimeEnabled);
        if (initSuccess) {
            m_emulator->applyJoystickInputBundle(sn.master, sn.device1, sn.device2,
                                                 sn.effKbd0, sn.effKbd1, sn.swap,
                                                 sn.preset0, sn.preset1,
                                                 sn.map0, sn.map1);
            m_emulator->setEmulationSpeed(speedPercentage);
        }
    }, Qt::BlockingQueuedConnection);

    if (!initSuccess) {
        QMessageBox::critical(this, "Error", "Failed to initialize Atari800 emulator");
        QApplication::quit();
        return;
    }
    qDebug() << "Applied joystick bundle after init - master:" << sn.master
             << "Dev1:" << sn.device1 << "Dev2:" << sn.device2
             << "KbdEff:" << sn.effKbd0 << sn.effKbd1;

    // Load and apply media settings (disk images, etc.)
    loadAndApplyMediaSettings();
    qDebug() << "Applied speed settings - Turbo:" << turboMode << "Index:" << speedIndex << "Percentage:" << speedPercentage;

    // Update toolbar to reflect loaded settings
    updateToolbarFromSettings();

    // Apply the current profile so emulator and QSettings match the selected profile.
    // This ensures that after reboot the correct profile (e.g. "offline" with NetSIO disabled) is applied.
    QString currentProfileName = m_profileManager->getCurrentProfileName();
    if (!currentProfileName.isEmpty()) {
        ConfigurationProfile profile = m_profileManager->loadProfile(currentProfileName);
        if (profile.isValid()) {
            qDebug() << "Applying current profile at startup:" << currentProfileName;
            applyProfileToEmulator(profile, false);
            m_emulator->setCurrentProfileName(currentProfileName);
        } else {
            // Profile file missing (e.g. deleted); switch to Default and apply it
            qWarning() << "Current profile not found or invalid:" << currentProfileName << "- switching to Default";
            m_profileManager->setCurrentProfileName("Default");
            ConfigurationProfile defaultProfile = m_profileManager->loadProfile("Default");
            if (defaultProfile.isValid()) {
                applyProfileToEmulator(defaultProfile, false);
                m_emulator->setCurrentProfileName("Default");
            }
        }
    }
}

void MainWindow::loadAndApplyMediaSettings()
{
    QSettings settings("8bitrelics", "Fujisan");

    qDebug() << "Loading and applying media settings...";

    // Load and apply cartridge settings first (before disk images)
    bool cartridgeEnabled = settings.value("machine/cartridgeEnabled", false).toBool();
    QString cartridgePath = settings.value("machine/cartridgePath", "").toString();

    if (cartridgeEnabled && !cartridgePath.isEmpty()) {
        qDebug() << "Auto-loading cartridge:" << cartridgePath;

        if (m_emulator->loadFile(cartridgePath)) {
            qDebug() << "Successfully auto-loaded cartridge:" << cartridgePath;
        } else {
            qDebug() << "Failed to auto-load cartridge:" << cartridgePath;
        }
    }

    // Load piggyback cartridge if enabled
    bool cartridge2Enabled = settings.value("machine/cartridge2Enabled", false).toBool();
    QString cartridge2Path = settings.value("machine/cartridge2Path", "").toString();

    if (cartridge2Enabled && !cartridge2Path.isEmpty()) {
        qDebug() << "Auto-loading piggyback cartridge:" << cartridge2Path;

        if (m_emulator->loadFile(cartridge2Path)) {
            qDebug() << "Successfully auto-loaded piggyback cartridge:" << cartridge2Path;
        } else {
            qDebug() << "Failed to auto-load piggyback cartridge:" << cartridge2Path;
        }
    }

    // Load and mount disk images for D1-D8
    // Skip loading saved disks if NetSIO is enabled - FujiNet will provide drive state
    bool netSIOEnabled = settings.value("media/netSIOEnabled", false).toBool();
    if (!netSIOEnabled) {
        for (int i = 0; i < 8; i++) {
            QString diskKey = QString("media/disk%1").arg(i + 1);
            bool diskEnabled = settings.value(diskKey + "Enabled", false).toBool();
            QString diskPath = settings.value(diskKey + "Path", "").toString();
            bool diskReadOnly = settings.value(diskKey + "ReadOnly", false).toBool();

            if (diskEnabled && !diskPath.isEmpty()) {
            qDebug() << QString("Auto-mounting D%1: %2 (read-only: %3)")
                        .arg(i + 1).arg(diskPath).arg(diskReadOnly);

            if (m_emulator->mountDiskImage(i + 1, diskPath, diskReadOnly)) {
                qDebug() << QString("Successfully auto-mounted D%1:").arg(i + 1);

                // Update the corresponding disk widget to reflect the mounted disk
                if (i + 1 == 1 && m_diskDrive1) {
                    // D1 is on toolbar
                    m_diskDrive1->setDriveEnabled(true);
                    m_diskDrive1->updateFromEmulator();
                } else if (i + 1 >= 2 && i + 1 <= 8 && m_mediaPeripheralsDock) {
                    // D2-D8 are in dock
                    DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(i + 1);
                    if (driveWidget) {
                        driveWidget->setDriveEnabled(true);
                        driveWidget->updateFromEmulator();
                    }
                }
            } else {
                qDebug() << QString("Failed to auto-mount D%1:").arg(i + 1);
            }
            }
        }
    } else {
        qDebug() << "NetSIO enabled - skipping saved disk loading (FujiNet will provide drive state)";
    }

    // Update cartridge widget from emulator state
    if (m_cartridgeWidget) {
        m_cartridgeWidget->updateFromEmulator();
    }

    // TODO: Load cassette settings
    bool cassetteEnabled = settings.value("media/cassetteEnabled", false).toBool();
    QString cassettePath = settings.value("media/cassettePath", "").toString();
    if (cassetteEnabled && !cassettePath.isEmpty()) {
        qDebug() << "Cassette auto-load not yet implemented";
    }

    // Hard drive settings (H1-H4)
    // Note: H: devices are configured during emulator initialization in atariemulator.cpp
    // Unlike disk drives, they don't need to be "mounted" - they're active once configured
    for (int i = 0; i < 4; i++) {
        QString hdKey = QString("media/hd%1").arg(i + 1);
        bool hdEnabled = settings.value(hdKey + "Enabled", false).toBool();
        QString hdPath = settings.value(hdKey + "Path", "").toString();

        if (hdEnabled && !hdPath.isEmpty()) {
            qDebug() << QString("H%1: configured at initialization with path:").arg(i + 1) << hdPath;
        }
    }

    qDebug() << "Media settings loaded and applied";
}

void MainWindow::saveDiskToSettings(int driveNumber, const QString& diskPath, bool readOnly)
{
    QSettings settings("8bitrelics", "Fujisan");
    QString diskKey = QString("media/disk%1").arg(driveNumber);

    settings.setValue(diskKey + "Enabled", true);
    settings.setValue(diskKey + "Path", diskPath);
    settings.setValue(diskKey + "ReadOnly", readOnly);
    settings.sync();

    qDebug() << QString("Saved D%1 to settings: %2 (read-only: %3)")
                .arg(driveNumber).arg(diskPath).arg(readOnly);
}

void MainWindow::clearDiskFromSettings(int driveNumber)
{
    QSettings settings("8bitrelics", "Fujisan");
    QString diskKey = QString("media/disk%1").arg(driveNumber);

    settings.setValue(diskKey + "Enabled", false);
    settings.setValue(diskKey + "Path", "");
    settings.setValue(diskKey + "ReadOnly", false);
    settings.sync();

    qDebug() << QString("Cleared D%1 from settings").arg(driveNumber);
}

void MainWindow::saveDriveStateToSettings(int driveNumber, bool enabled)
{
    QSettings settings("8bitrelics", "Fujisan");
    QString diskKey = QString("media/disk%1").arg(driveNumber);

    // Only update the enabled state, preserve existing path and read-only settings
    settings.setValue(diskKey + "Enabled", enabled);
    settings.sync();

    qDebug() << QString("Saved D%1 state to settings: %2").arg(driveNumber).arg(enabled ? "enabled" : "disabled");
}

void MainWindow::loadVideoSettings()
{
    QSettings settings("8bitrelics", "Fujisan");
    m_keepAspectRatio = settings.value("video/keepAspectRatio", true).toBool();
    m_startInFullscreen = settings.value("video/fullscreenMode", false).toBool();

    // Load scaling settings
    bool integerScaling = settings.value("video/integerScaling", true).toBool();
    bool scalingFilter = settings.value("video/scalingFilter", true).toBool();
    QString fitScreen = settings.value("video/fitScreen", "both").toString();
    double overscanFactor = settings.value("video/overscanFactor", 1.0).toDouble();

    const CrtSettings crt = CrtSettings::load(settings);

    // Apply scaling settings to emulator widget
    if (m_emulatorWidget) {
        m_emulatorWidget->setScalingSettings(integerScaling, scalingFilter, fitScreen, m_keepAspectRatio, overscanFactor);
    }
    applyCrtSettings(crt);

    // Apply fullscreen setting based on preference
    if (m_startInFullscreen && !m_isInCustomFullscreen) {
        enterCustomFullscreen();
    } else if (!m_startInFullscreen && m_isInCustomFullscreen) {
        exitCustomFullscreen();
    }

    qDebug() << "Video settings loaded - Keep aspect ratio:" << m_keepAspectRatio
             << "Start fullscreen:" << m_startInFullscreen
             << "Integer scaling:" << integerScaling
             << "Scaling filter:" << scalingFilter
             << "Fit screen:" << fitScreen
             << "Overscan factor:" << overscanFactor
             << "CRT effect:" << crt.enabled;
}

void MainWindow::applyCrtSettings(const CrtSettings& crt)
{
    if (m_emulatorWidget) {
        m_emulatorWidget->setCrtSettings(crt);
    }
    if (m_fullscreenEmulatorWidget) {
        m_fullscreenEmulatorWidget->setCrtSettings(crt);
    }
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);

    if (m_keepAspectRatio && m_emulatorWidget) {
        // Calculate the 4:3 aspect ratio constraints
        const double targetAspectRatio = 4.0 / 3.0;

        // Get the current size of the central widget area (excluding toolbar/menubar)
        QSize currentSize = event->size();
        int toolbarHeight = m_toolBar->height();
        int menuHeight = menuBar()->height();
        int statusHeight = statusBar()->height();

        int availableWidth = currentSize.width();
        int availableHeight = currentSize.height() - toolbarHeight - menuHeight - statusHeight;

        // Calculate the optimal size maintaining 4:3 ratio
        int optimalWidth, optimalHeight;

        if ((double)availableWidth / availableHeight > targetAspectRatio) {
            // Window is too wide, constrain by height
            optimalHeight = availableHeight;
            optimalWidth = (int)(optimalHeight * targetAspectRatio);
        } else {
            // Window is too tall, constrain by width
            optimalWidth = availableWidth;
            optimalHeight = (int)(optimalWidth / targetAspectRatio);
        }

        // Calculate the total window size needed
        int totalWidth = optimalWidth;
        int totalHeight = optimalHeight + toolbarHeight + menuHeight + statusHeight;

        // Only resize if the current size doesn't match our target
        QSize targetSize(totalWidth, totalHeight);
        if (event->size() != targetSize) {
            // Temporarily disable aspect ratio to prevent infinite recursion
            bool wasKeepingAspect = m_keepAspectRatio;
            m_keepAspectRatio = false;
            resize(targetSize);
            m_keepAspectRatio = wasKeepingAspect;
        }
    }
}

bool MainWindow::eventFilter(QObject *object, QEvent *event)
{
    if (m_fullscreenEmulatorWidget && object == m_fullscreenEmulatorWidget
        && event->type() == QEvent::KeyPress) {
        QKeyEvent *keyEvent = static_cast<QKeyEvent*>(event);

        // Handle fullscreen toggle shortcut
#ifdef Q_OS_MACOS
        const Qt::KeyboardModifiers mod = keyEvent->modifiers();
        if ((mod & (Qt::ControlModifier | Qt::MetaModifier)) && keyEvent->key() == Qt::Key_Return) {
#else
        if (keyEvent->key() == Qt::Key_F11) {
#endif
            toggleFullscreen();
            return true;
        }
        // Do not intercept Escape: it maps to the Atari Escape key (AKEY_ESCAPE).
    }

    const QEvent::Type et = event->type();
    if (et == QEvent::MouseButtonRelease || et == QEvent::Wheel) {
        QWidget *w = qobject_cast<QWidget*>(object);
        if (w && widgetIsUnderChrome(w) && !shouldSuppressChromeFocusRestore(w, et)) {
            QTimer::singleShot(0, this, &MainWindow::restoreEmulatorFocus);
        }
    }

    return QMainWindow::eventFilter(object, event);
}

void MainWindow::toggleDebugger()
{
    if (m_debuggerDock->isVisible()) {
        m_debuggerDock->hide();
    } else {
        m_debuggerDock->show();
        m_debuggerWidget->updateCPUState();
        m_debuggerWidget->updateMemoryView();
    }
    restoreEmulatorFocus();
}

void MainWindow::quickSaveState()
{
    // Update emulator with current profile name
    QString profileName = m_profileCombo->currentText();
    m_emulator->setCurrentProfileName(profileName);

    if (m_emulator->quickSaveState()) {
        statusBar()->showMessage("Quick state saved", 2000);
    } else {
        QMessageBox::warning(this, "Quick Save Failed", "Failed to save state");
    }

    // Restore focus to emulator widget (fixes Windows/Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::quickLoadState()
{
    if (m_emulator->quickLoadState()) {
        // Get the profile name from the loaded state
        QString profileName = m_emulator->getCurrentProfileName();

        // Sync ProfileManager so the persisted current profile matches the loaded state
        if (!profileName.isEmpty() && m_profileManager->profileExists(profileName)) {
            m_profileManager->setCurrentProfileName(profileName);
        }

        // Try to select the profile in the combo box
        int index = m_profileCombo->findText(profileName);
        if (index >= 0) {
            m_profileCombo->setCurrentIndex(index);
        } else if (!profileName.isEmpty() && profileName != "Default") {
            statusBar()->showMessage(QString("Profile '%1' not found, using current").arg(profileName), 3000);
        }

        statusBar()->showMessage("Quick state loaded", 2000);
    } else {
        QMessageBox::warning(this, "Quick Load Failed", "No quick save state found");
    }

    // Restore focus to emulator widget (fixes Windows/Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::saveState()
{
    QString filename = QFileDialog::getSaveFileName(this,
        "Save State",
        QDir::homePath(),
        "Atari State Files (*.a8s);;All Files (*)");

    if (!filename.isEmpty()) {
        // Ensure .a8s extension
        if (!filename.endsWith(".a8s", Qt::CaseInsensitive)) {
            filename += ".a8s";
        }

        // Update emulator with current profile name
        QString profileName = m_profileCombo->currentText();
        m_emulator->setCurrentProfileName(profileName);

        if (m_emulator->saveState(filename)) {
            statusBar()->showMessage(QString("State saved to %1").arg(QFileInfo(filename).fileName()), 3000);
        } else {
            QMessageBox::warning(this, "Save Failed", "Failed to save state");
        }
    }

    // Restore focus to emulator widget after file dialog closes (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::loadState()
{
    QString filename = QFileDialog::getOpenFileName(this,
        "Load State",
        QDir::homePath(),
        "Atari State Files (*.a8s);;All Files (*)");

    if (!filename.isEmpty()) {
        if (m_emulator->loadState(filename)) {
            // Get the profile name from the loaded state
            QString profileName = m_emulator->getCurrentProfileName();

            // Sync ProfileManager so the persisted current profile matches the loaded state
            if (!profileName.isEmpty() && m_profileManager->profileExists(profileName)) {
                m_profileManager->setCurrentProfileName(profileName);
            }

            // Try to select the profile in the combo box
            int index = m_profileCombo->findText(profileName);
            if (index >= 0) {
                m_profileCombo->setCurrentIndex(index);
            } else if (!profileName.isEmpty() && profileName != "Default") {
                statusBar()->showMessage(QString("Profile '%1' not found, using current").arg(profileName), 3000);
            }

            statusBar()->showMessage(QString("State loaded from %1").arg(QFileInfo(filename).fileName()), 3000);
        } else {
            QMessageBox::warning(this, "Load Failed", "Failed to load state");
        }
    }

    // Restore focus to emulator widget after file dialog closes (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::pasteText()
{
    if (!m_emulator) {
        return;
    }

    QClipboard* clipboard = QApplication::clipboard();
    QString text = clipboard->text();

    if (text.isEmpty()) {
        qDebug() << "Clipboard is empty, nothing to paste";
        // Restore focus to emulator widget (fixes Linux focus loss)
        if (m_emulatorWidget) {
            m_emulatorWidget->setFocus();
        }
        return;
    }

    sendTextToEmulator(text);
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::sendTextToEmulator(const QString& text)
{
    if (!m_emulator || text.isEmpty()) {
        return;
    }

    // Stop any existing paste operation
    if (m_pasteTimer->isActive()) {
        m_pasteTimer->stop();
        // Restore original speed if previous paste was interrupted
        m_emulator->setEmulationSpeed(m_originalEmulationSpeed);
    }

    // Save current emulation speed and boost to 200% for fast, reliable pasting
    m_originalEmulationSpeed = m_emulator->getCurrentEmulationSpeed();
    m_emulator->setEmulationSpeed(200);

    // Use fixed timer interval optimized for 200% speed
    m_pasteTimer->setInterval(37);  // ~37ms per character at 2x speed

    // Turn off CAPS LOCK before pasting to ensure correct case handling
    // CAPS LOCK state affects whether lowercase/uppercase works correctly
    m_emulator->injectAKey(AKEY_CAPSTOGGLE);
    QThread::msleep(100);  // Give CAPS LOCK toggle time to process

    // Setup the paste buffer
    m_pasteBuffer = text;
    m_pasteIndex = 0;

    // Start the timer to send characters
    m_pasteTimer->start();

}

void MainWindow::sendNextCharacter()
{
    if (!m_emulator) {
        return;
    }

    // Check if we've finished all characters
    if (m_pasteIndex >= m_pasteBuffer.length()) {
        // Finished pasting - restore CAPS LOCK state and original emulation speed
        m_pasteTimer->stop();
        m_emulator->injectAKey(AKEY_CAPSTOGGLE);
        m_emulator->setEmulationSpeed(m_originalEmulationSpeed);
        m_pasteBuffer.clear();
        m_pasteIndex = 0;
        return;
    }

    // Wait until inject hold/post-release finished and OS CH ($02FC) clear — otherwise
    // repeated characters or fast OS buffer can drop keys.
    if (!m_emulator->isCharacterInjectionIdle()) {
        return;
    }

    QChar ch = m_pasteBuffer.at(m_pasteIndex);
    m_emulator->injectCharacter(ch.toLatin1());
    m_pasteIndex++;
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
#ifdef Q_OS_MACOS
    fujisanConfigureMacMainWindowNoNativeFullscreen(this);
#endif
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    QElapsedTimer quitTimer;
    quitTimer.start();

    if (m_quitTeardownDone) {
        event->accept();
        return;
    }

    // Hide first so the window disappears immediately; remaining teardown happens "behind" it.
    hide();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 5);

    // Exit fullscreen if active
    if (m_isInCustomFullscreen) {
        exitCustomFullscreen();
    }

    // Stop paste timer if running and restore speed
    if (m_pasteTimer && m_pasteTimer->isActive()) {
        m_pasteTimer->stop();
        if (m_emulator) {
            m_emulator->setEmulationSpeed(m_originalEmulationSpeed);
        }
    }

    // Step 1 (non-blocking): kick the worker so it starts tearing down on its own thread.
    // We do this before the FujiNet stop so the two teardowns overlap in real wall time
    // even though both helpers run on the GUI thread (the worker proceeds on its own).
    kickEmulatorWorkerShutdown();

    // Step 2: stop FujiNet on the GUI thread. QProcess is thread-affined to the GUI thread,
    // so this MUST stay here. Touching it from another thread caused QSocketNotifier
    // warnings and a delayed segfault in QCoreApplication::notifyInternal2 at exit time.
    shutdownFujiNetOnQuit();

    // Step 3: now wait for the worker we kicked in Step 1.
    joinEmulatorWorkerShutdown();

    // Drain any cross-thread events queued during teardown before we return control to
    // the QApplication event loop (which is about to start the quit chain).
    QCoreApplication::sendPostedEvents();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 5);

    m_quitTeardownDone = true;
    qDebug() << "closeEvent quit path completed in" << quitTimer.elapsed() << "ms";
    event->accept();
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);

    if (event->type() == QEvent::PaletteChange) {
        // Update the toolbar logo when the theme changes
        updateToolbarLogo();
        // Update button styles for the new theme
        updateToolbarButtonStyles();
    }
}

void MainWindow::refreshProfileList()
{
    if (!m_profileCombo || !m_profileManager) return;

    QString currentProfile = m_profileCombo->currentText();
    m_profileCombo->clear();

    QStringList profiles = m_profileManager->getProfileNames();
    m_profileCombo->addItems(profiles);

    // Restore selection if possible
    if (!currentProfile.isEmpty()) {
        int index = m_profileCombo->findText(currentProfile);
        if (index >= 0) {
            m_profileCombo->setCurrentIndex(index);
        }
    }

    // Always update to show current profile from ProfileManager
    QString currentProfileName = m_profileManager->getCurrentProfileName();
    if (!currentProfileName.isEmpty()) {
        int index = m_profileCombo->findText(currentProfileName);
        if (index >= 0 && m_profileCombo->currentIndex() != index) {
            qDebug() << "=== [REFRESH PROFILE LIST] Setting toolbar combo to current profile:" << currentProfileName;
            m_profileCombo->blockSignals(true);
            m_profileCombo->setCurrentIndex(index);
            m_profileCombo->blockSignals(false);
        }
    }
}

void MainWindow::onLoadProfile()
{
    if (!m_profileCombo || !m_profileManager) return;

    QString profileName = m_profileCombo->currentText();
    if (profileName.isEmpty()) return;

    qDebug() << "Loading profile:" << profileName;

    ConfigurationProfile profile = m_profileManager->loadProfile(profileName);
    if (profile.isValid()) {
        // Apply profile to emulator
        applyProfileToEmulator(profile);

        // Update current profile
        m_profileManager->setCurrentProfileName(profileName);

        qDebug() << "Profile loaded successfully:" << profileName;
    } else {
        qWarning() << "Failed to load profile:" << profileName;
    }

    // Restore focus to emulator widget (fixes Windows/Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::onProfileChanged(const QString& profileName)
{
    // Update toolbar profile dropdown to reflect the new profile
    if (m_profileCombo) {
        int index = m_profileCombo->findText(profileName);
        if (index >= 0) {
            m_profileCombo->blockSignals(true);
            m_profileCombo->setCurrentIndex(index);
            m_profileCombo->blockSignals(false);
        }
    }
}

void MainWindow::updateCurrentProfile(const std::function<void(ConfigurationProfile&)>& change)
{
    if (!m_profileManager) return;

    const QString name = m_profileManager->getCurrentProfileName();
    if (name.isEmpty() || !m_profileManager->profileExists(name)) return;

    ConfigurationProfile profile = ProfileStorage::loadProfileFromFile(name);
    if (!profile.isValid()) {
        qWarning() << "Cannot update current profile, failed to load:" << name;
        return;
    }

    change(profile);
    m_profileManager->saveProfile(name, profile);
}

void MainWindow::applyProfileToEmulator(const ConfigurationProfile& profile, bool fullRestart)
{
    if (!m_emulator) return;

    // Apply machine configuration
    m_emulator->setMachineType(profile.machineType);
    m_emulator->setVideoSystem(profile.videoSystem);
    m_emulator->setBasicEnabled(profile.basicEnabled);

    // Apply audio configuration
    m_emulator->enableAudio(profile.audioEnabled);
    m_emulator->setVolume(profile.audioVolume / 100.0);

    // Apply speed settings
    int speedPercentage;
    if (profile.turboMode) {
        // Turbo mode = host speed (unlimited)
        speedPercentage = 0;
    } else if (profile.emulationSpeedIndex == 0) {
        // Index 0 = 0.5x speed
        speedPercentage = 50;
    } else {
        // Index 1-10 = 1x-10x speed (index * 100)
        speedPercentage = profile.emulationSpeedIndex * 100;
    }
    m_emulator->setEmulationSpeed(speedPercentage);

    // Update toolbar speed toggle to reflect profile speed
    if (m_speedToggle) {
        m_speedToggle->blockSignals(true);
        m_speedToggle->setChecked(profile.turboMode); // Turbo mode = Full speed toggle ON
        m_speedToggle->blockSignals(false);
    }

    // Update status bar to reflect profile speed
    updateSpeedStatus();

    // Save profile values to QSettings so Settings Dialog and toolbar will show correct values
    QSettings settings("8bitrelics", "Fujisan");

    // Check if NetSIO state is changing (read old state BEFORE saving new value)
    bool oldNetSIOState = settings.value("media/netSIOEnabled", false).toBool();
    bool newNetSIOState = profile.netSIOEnabled;
    qDebug() << "=== [TOOLBAR PROFILE] NetSIO state check - Old:" << oldNetSIOState << "New:" << newNetSIOState;

    settings.setValue("machine/type", profile.machineType);
    settings.setValue("machine/videoSystem", profile.videoSystem);
    settings.setValue("machine/basicEnabled", profile.basicEnabled);
    settings.setValue("machine/turboMode", profile.turboMode);
    settings.setValue("machine/speedToggleOn", profile.turboMode); // toggle ON when host speed profile
    settings.setValue("machine/emulationSpeedIndex", profile.emulationSpeedIndex);

    {
        QString pj1 = profile.joystick1Device;
        if (pj1.isEmpty()) {
            pj1 = profile.kbdJoy0Enabled ? QStringLiteral("keyboard") : QStringLiteral("none");
        }
        QString pj2 = profile.joystick2Device;
        if (pj2.isEmpty()) {
            pj2 = profile.kbdJoy1Enabled ? QStringLiteral("keyboard") : QStringLiteral("none");
        }
        settings.setValue(QStringLiteral("input/joystickEnabled"), profile.joystickEnabled);
        settings.setValue(QStringLiteral("input/joystick1Device"), pj1);
        settings.setValue(QStringLiteral("input/joystick2Device"), pj2);
        settings.setValue(QStringLiteral("input/joystick1Preset"), profile.joystick1Preset);
        settings.setValue(QStringLiteral("input/joystick2Preset"), profile.joystick2Preset);
        settings.setValue(QStringLiteral("input/joy0KeyMap"), profile.joystick1KeyMap);
        settings.setValue(QStringLiteral("input/joy1KeyMap"), profile.joystick2KeyMap);
        settings.setValue(QStringLiteral("input/swapJoysticks"), profile.swapJoysticks);
        settings.setValue(QStringLiteral("input/kbdJoy0Enabled"), profile.kbdJoy0Enabled);
        settings.setValue(QStringLiteral("input/kbdJoy1Enabled"), profile.kbdJoy1Enabled);
    }

    // Update UI to reflect changes (must happen after settings are saved above)
    updateToolbarFromSettings();
    settings.setValue("audio/enabled", profile.audioEnabled);
    settings.setValue("audio/volume", profile.audioVolume);
    settings.setValue("media/netSIOEnabled", profile.netSIOEnabled);
    settings.setValue("fastbasic/buildPanelEnabled", profile.fastbasicBuildPanelEnabled);

    if (m_fastbasicBuildPanel) {
        m_fastbasicBuildPanel->setVisible(profile.fastbasicBuildPanelEnabled);
    }

    // CRITICAL: Start/stop FujiNet-PC BEFORE emulator restart if NetSIO state changed
    // FujiNet must be running before emulator initializes with NetSIO enabled
    if (oldNetSIOState != newNetSIOState) {
        qDebug() << "=== [TOOLBAR PROFILE] NetSIO CHANGED! Calling onNetSIOEnabledChanged with:" << newNetSIOState;
        onNetSIOEnabledChanged(newNetSIOState);
        // Add delay to let FujiNet-PC start before emulator initializes
        if (newNetSIOState) {
            qDebug() << "=== [TOOLBAR PROFILE] Waiting 500ms for FujiNet-PC to start...";
            QEventLoop loop;
            QTimer::singleShot(500, &loop, &QEventLoop::quit);
            loop.exec();
        }
    } else {
        qDebug() << "=== [TOOLBAR PROFILE] NetSIO unchanged, no FujiNet action needed";
    }

    const bool netSioChanged = (oldNetSIOState != newNetSIOState);
    const bool needRestart = fullRestart || netSioChanged;

    // At startup, loadInitialSettings() already called initializeWithNetSIOConfig() with
    // the same machine/media settings as this profile — restarting here would tear down
    // libatari800 and netsio twice and make FujiNet-PC boot, stop, then boot again.
    if (needRestart) {
        // Must use restartEmulator() not coldBoot() because NetSIO requires full reinitialization
        qDebug() << "=== [TOOLBAR PROFILE] Calling restartEmulator() to apply profile changes"
                 << "(fullRestart:" << fullRestart << "netSioChanged:" << netSioChanged << ")";
        restartEmulator();
    } else {
        qDebug() << "=== [TOOLBAR PROFILE] Skipping restartEmulator() — emulator already matches"
                    " profile (startup sync only)";
    }

    qDebug() << "Applied profile to emulator:" << profile.name
             << (needRestart ? "(rebooted)" : "(no restart)")
             << "Speed:" << speedPercentage << "% (Turbo:" << profile.turboMode << ")";
}

QString MainWindow::extractMediaFromZip(const QString& zipPath)
{
    const QString zipName = QFileInfo(zipPath).fileName();
    QString error;
    const QStringList entries = ZipMedia::mediaEntries(zipPath, &error);

    if (entries.isEmpty()) {
        const QString message = error.isEmpty()
            ? QString("No Atari disk images, executables or cartridges found in %1.").arg(zipName)
            : QString("Cannot read %1:\n%2").arg(zipName, error);
        QMessageBox::warning(this, "Zip Archive", message);
        return QString();
    }

    QString entry = entries.first();
    if (entries.size() > 1) {
        bool ok = false;
        entry = QInputDialog::getItem(this, "Open from Zip",
            QString("%1 contains several Atari files.\nChoose the one to open:").arg(zipName),
            entries, 0, false, &ok);
        if (!ok) {
            return QString();
        }
    }

    const QString path = ZipMedia::extractEntry(zipPath, entry, &error);
    if (path.isEmpty()) {
        QMessageBox::warning(this, "Zip Archive",
            QString("Cannot extract %1 from %2:\n%3").arg(entry, zipName, error));
        return QString();
    }

    qDebug() << "Extracted" << entry << "from" << zipPath << "to" << path;
    return path;
}

void MainWindow::onZipDroppedOnEmulator(const QString& zipPath)
{
    const QString path = extractMediaFromZip(zipPath);

    if (!path.isEmpty()) {
        if (ZipMedia::isDiskImage(path)) {
            onDiskDroppedOnEmulator(path);
        } else if (m_emulator && m_emulator->loadFile(path)) {
            statusBar()->showMessage("Loaded: " + QFileInfo(path).fileName(), 3000);
        } else {
            QMessageBox::warning(this, "Error", "Failed to load file: " + QFileInfo(path).fileName());
        }
    }

    restoreEmulatorFocus();
}

void MainWindow::onDiskDroppedOnEmulator(const QString& filename)
{
    if (!m_emulator || !m_diskDrive1) {
        qWarning() << "Cannot mount disk - emulator or D1 drive not initialized";
        return;
    }

    QFileInfo fileInfo(filename);
    qDebug() << "Mounting disk image dropped on emulator to D1:" << filename;

    // Check if we should use FujiNet mode
    if (m_netSIOEnabled && m_diskDrive1->getDriveMode() == DiskDriveWidget::FUJINET) {
        // FujiNet mode - copy to SD and mount via FujiNet API
        QString sdPath = getFujiNetSDPath();

        if (sdPath.isEmpty()) {
            QMessageBox::warning(this, "FujiNet Error",
                "Cannot determine FujiNet SD path. Please check FujiNet installation.");
            return;
        }

        QDir sdDir(sdPath);
        if (!sdDir.exists()) {
            if (!sdDir.mkpath(".")) {
                QMessageBox::warning(this, "FujiNet Error",
                    QString("Cannot create SD directory: %1").arg(sdPath));
                return;
            }
        }

        // Copy file to SD folder
        QString destPath = sdPath + "/" + fileInfo.fileName();
        if (QFile::exists(destPath)) {
            QFile::remove(destPath);
        }
        if (!QFile::copy(filename, destPath)) {
            QMessageBox::warning(this, "FujiNet Error",
                QString("Failed to copy disk image to SD folder:\n%1").arg(destPath));
            return;
        }

        qDebug() << "Copied disk to SD folder for FujiNet:" << destPath;

        // Mount via FujiNet API (D1 = slot 0, hostslot 0)
        QString sdRelativePath = "/" + fileInfo.fileName();
        m_fujinetService->mount(0, 0, sdRelativePath, false);

        statusBar()->showMessage(QString("Mounting via FujiNet: %1").arg(fileInfo.fileName()), 3000);
        return;
    }

    // Local mode - enable D1 drive if it's currently disabled
    if (!m_diskDrive1->isDriveEnabled()) {
        qDebug() << "Enabling D1 drive for dropped disk";
        m_diskDrive1->setDriveEnabled(true);
        saveDriveStateToSettings(1, true);
    }

    // Mount the disk image to D1
    if (m_emulator->mountDiskImage(1, filename, false)) {
        qDebug() << "Successfully mounted disk to D1:" << fileInfo.fileName();

        // Save disk to settings
        saveDiskToSettings(1, filename, false);

        // Update D1 widget UI to reflect the new disk
        if (m_diskDrive1) {
            m_diskDrive1->updateFromEmulator();
            qDebug() << "Updated D1 widget state to reflect mounted disk";
        }

        // Show status message
        statusBar()->showMessage(QString("Disk mounted to D1: %1 - Rebooting...").arg(fileInfo.fileName()), 3000);

        // Perform cold restart to boot from the new disk
        QMetaObject::invokeMethod(m_emulator, "coldRestart", Qt::QueuedConnection);
        qDebug() << "Cold restart triggered after mounting disk to D1";

    } else {
        qWarning() << "Failed to mount disk image to D1:" << filename;
        statusBar()->showMessage(QString("Failed to mount disk: %1").arg(fileInfo.fileName()), 5000);
    }
}

void MainWindow::onPrinterEnabledChanged(bool enabled)
{
    // FujiNet-PC printer (network printing)
    if (m_fujinetService) {
        QString printerType = m_mediaPeripheralsDock
                            ->getPrinterWidget()
                            ->getPrinterType();

        m_fujinetService->configurePrinter(printerType, enabled);

        if (enabled) {
            statusBar()->showMessage("FujiNet printer enabled - real-time notifications active", 2000);
            qDebug() << "FujiNet printer enabled via MainWindow";
        } else {
            statusBar()->showMessage("FujiNet printer disabled", 2000);
            qDebug() << "FujiNet printer disabled via MainWindow";
        }
    }

    // Note: Local P: device printer is disabled (not working in atari800 core)
}

void MainWindow::onPrinterOutputFormatChanged(const QString& format)
{
    qDebug() << "Printer output format changed to:" << format;
    // Format changes are handled internally by PrinterWidget
}

void MainWindow::onPrinterTypeChanged(const QString& type)
{
    qDebug() << "Printer type changed to:" << type;

    // Update FujiNet-PC printer configuration
    if (m_fujinetService) {
        bool enabled = m_mediaPeripheralsDock
                      ->getPrinterWidget()
                      ->isPrinterEnabled();

        m_fujinetService->configurePrinter(type, enabled);
    }
}

void MainWindow::toggleTCPServer()
{
    if (m_tcpServer->isRunning()) {
        // Stop the TCP server
        m_tcpServer->stopServer();
        m_tcpServerAction->setChecked(false);
        m_tcpServerAction->setText("&TCP Server");
        m_tcpServerAction->setToolTip("Start TCP server for remote control");

        statusBar()->showMessage("TCP Server stopped", 3000);
        qDebug() << "TCP Server stopped by user";
    } else {
        // Start the TCP server
        QSettings settings;
        int tcpPort = settings.value("emulator/tcpServerPort", 6502).toInt();

        bool success = m_tcpServer->startServer(tcpPort);
        if (success) {
            m_tcpServerAction->setChecked(true);
            m_tcpServerAction->setText("&TCP Server (Running)");
            m_tcpServerAction->setToolTip(QString("Stop TCP server (currently running on localhost:%1)").arg(tcpPort));

            statusBar()->showMessage(QString("TCP Server started on localhost:%1").arg(tcpPort), 5000);
            qDebug() << "TCP Server started successfully on port" << tcpPort;
        } else {
            m_tcpServerAction->setChecked(false);
            statusBar()->showMessage(QString("Failed to start TCP Server on port %1").arg(tcpPort), 5000);
            qDebug() << "Failed to start TCP Server on port" << tcpPort;
        }
    }
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::requestEmulatorRestart()
{
    // This is called by the TCP server to perform a proper restart with new configuration
    qDebug() << "TCP Server requested emulator restart with configuration changes";
    qDebug() << "Current BASIC setting before restart:" << m_emulator->isBasicEnabled();
    qDebug() << "Current machine type:" << m_emulator->getMachineType();
    qDebug() << "Current video system:" << m_emulator->getVideoSystem();
    restartEmulator();
}

bool MainWindow::setHardDrivePathViaTCP(int driveNumber, const QString& path)
{
    qDebug() << "MainWindow::setHardDrivePathViaTCP called for drive" << driveNumber << "path:" << path;

    if (driveNumber < 1 || driveNumber > 4) {
        qWarning() << "Invalid drive number. Must be 1-4.";
        return false;
    }

    if (path.isEmpty()) {
        qWarning() << "Path cannot be empty.";
        return false;
    }

    QFileInfo dirInfo(path);
    if (!dirInfo.exists()) {
        qWarning() << "Path does not exist:" << path;
        return false;
    }
    if (!dirInfo.isDir()) {
        qWarning() << "Path is not a directory:" << path;
        return false;
    }

    QString canonicalPath = dirInfo.canonicalFilePath();
    QSettings settings("8bitrelics", "Fujisan");
    QString hdKey = QString("media/hd%1").arg(driveNumber);
    settings.setValue(hdKey + "Enabled", true);
    settings.setValue(hdKey + "Path", canonicalPath);

    qDebug() << QString("H%1: configured via TCP with path:").arg(driveNumber) << canonicalPath;

    // Hot-swap the H: path in the running atari800 core instead of doing a full
    // restartEmulator() (which tears down and rebuilds everything).  This avoids an
    // extra visible reset and keeps FujiNet-PC connected.
    m_emulator->updateHardDrivePath(driveNumber, canonicalPath);
    return true;
}

bool MainWindow::insertDiskViaTCP(int driveNumber, const QString& diskPath)
{
    qDebug() << "MainWindow::insertDiskViaTCP called for drive" << driveNumber << "path:" << diskPath;

    if (driveNumber == 1 && m_diskDrive1) {
        // For D1, use the toolbar disk drive widget
        m_diskDrive1->setDriveEnabled(true);  // Enable the drive first
        m_diskDrive1->insertDisk(diskPath);   // Insert the disk
        return true;
    } else if (driveNumber >= 2 && driveNumber <= 8 && m_mediaPeripheralsDock) {
        // For D2-D8, use the widget from MediaPeripheralsDock
        DiskDriveWidget* widget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
        if (widget) {
            widget->setDriveEnabled(true);  // Enable the drive first
            widget->insertDisk(diskPath);   // Insert the disk
            return true;
        }
    }

    qDebug() << "MainWindow::insertDiskViaTCP failed - invalid drive or widget not available";
    return false;
}

bool MainWindow::ejectDiskViaTCP(int driveNumber)
{
    qDebug() << "MainWindow::ejectDiskViaTCP called for drive" << driveNumber;

    if (driveNumber == 1 && m_diskDrive1) {
        // For D1, use the toolbar disk drive widget
        m_diskDrive1->ejectDisk();
        return true;
    } else if (driveNumber >= 2 && driveNumber <= 8 && m_mediaPeripheralsDock) {
        // For D2-D8, use the widget from MediaPeripheralsDock
        DiskDriveWidget* widget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
        if (widget) {
            widget->ejectDisk();
            return true;
        }
    }

    qDebug() << "MainWindow::ejectDiskViaTCP failed - invalid drive or widget not available";
    return false;
}

bool MainWindow::enableDriveViaTCP(int driveNumber, bool enabled)
{
    qDebug() << "MainWindow::enableDriveViaTCP called for drive" << driveNumber << "enabled:" << enabled;

    if (driveNumber == 1 && m_diskDrive1) {
        // For D1, use the toolbar disk drive widget
        m_diskDrive1->setDriveEnabled(enabled);
        return true;
    } else if (driveNumber >= 2 && driveNumber <= 8 && m_mediaPeripheralsDock) {
        // For D2-D8, use the widget from MediaPeripheralsDock
        DiskDriveWidget* widget = m_mediaPeripheralsDock->getDriveWidget(driveNumber);
        if (widget) {
            widget->setDriveEnabled(enabled);
            return true;
        }
    }

    qDebug() << "MainWindow::enableDriveViaTCP failed - invalid drive or widget not available";
    return false;
}

bool MainWindow::insertCartridgeViaTCP(const QString& cartridgePath)
{
    qDebug() << "MainWindow::insertCartridgeViaTCP called with path:" << cartridgePath;

    if (m_cartridgeWidget) {
        m_cartridgeWidget->loadCartridge(cartridgePath);
        return true;
    }

    qDebug() << "MainWindow::insertCartridgeViaTCP failed - cartridge widget not available";
    return false;
}

bool MainWindow::ejectCartridgeViaTCP()
{
    qDebug() << "MainWindow::ejectCartridgeViaTCP called";

    if (m_cartridgeWidget) {
        m_cartridgeWidget->ejectCartridge();
        return true;
    }

    qDebug() << "MainWindow::ejectCartridgeViaTCP failed - cartridge widget not available";
    return false;
}

void MainWindow::applyProfileViaTCP(const ConfigurationProfile& profile)
{
    qDebug() << "MainWindow::applyProfileViaTCP called for profile:" << profile.name;

    // Apply the profile using the existing private method
    applyProfileToEmulator(profile);

    // Update current profile name in the manager
    if (m_profileManager) {
        m_profileManager->setCurrentProfileName(profile.name);
    }

    // Update the profile combo box to reflect the change
    if (m_profileCombo) {
        int index = m_profileCombo->findText(profile.name);
        if (index >= 0) {
            m_profileCombo->setCurrentIndex(index);
            qDebug() << "Updated profile combo box to:" << profile.name;
        } else {
            qWarning() << "Profile not found in combo box:" << profile.name;
        }
    }
}

void MainWindow::togglePause()
{
    if (m_emulator->isEmulationPaused()) {
        QMetaObject::invokeMethod(m_emulator, "resumeEmulation", Qt::QueuedConnection);
        m_pauseButton->setText("PAUSE");
        m_pauseAction->setText("&Pause");
        m_pauseAction->setChecked(false);
        m_specialPauseAction->setText("&PAUSE (Ctrl+P)");
        statusBar()->showMessage("Emulation resumed", 2000);
    } else {
        QMetaObject::invokeMethod(m_emulator, "pauseEmulation", Qt::QueuedConnection);
        m_pauseButton->setText("RESUME");
        m_pauseAction->setText("&Resume");
        m_pauseAction->setChecked(true);
        m_specialPauseAction->setText("&RESUME (Ctrl+P)");
        statusBar()->showMessage("Emulation paused", 2000);
    }
    // Restore focus to emulator widget (fixes Linux focus loss)
    if (m_emulatorWidget) {
        m_emulatorWidget->setFocus();
    }
}

void MainWindow::updateFujiNetConfigFile(const QString& configPath, int netsioPort)
{
    // Read existing config file
    QFile file(configPath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Failed to open config file for reading:" << configPath;
        return;
    }

    QString content = file.readAll();
    file.close();

    // Update or add [BOIP] section with port
    QStringList lines = content.split('\n');
    bool inBoipSection = false;
    bool portFound = false;
    QStringList updatedLines;

    for (const QString& line : lines) {
        QString trimmed = line.trimmed();
        if (trimmed.startsWith('[')) {
            inBoipSection = (trimmed == "[BOIP]");
            updatedLines.append(line);
            continue;
        }

        if (inBoipSection && trimmed.startsWith("port=")) {
            updatedLines.append(QString("port=%1").arg(netsioPort));
            portFound = true;
        } else {
            updatedLines.append(line);
        }
    }

    // If we didn't find the port setting in [BOIP] section, add it
    if (inBoipSection && !portFound) {
        updatedLines.append(QString("port=%1").arg(netsioPort));
    }

    // Write back to config file
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        qWarning() << "Failed to open config file for writing:" << configPath;
        return;
    }

    QTextStream out(&file);
    out << updatedLines.join('\n');
    file.close();

    qDebug() << "Updated FujiNet config file" << configPath << "with NetSIO port:" << netsioPort;
}

void MainWindow::startFujiNetWithSavedSettings()
{
    if (!m_fujinetProcessManager || !m_fujinetBinaryManager) {
        qWarning() << "FujiNet managers not initialized - cannot start";
        return;
    }

    QSettings settings;

    QString bundledPath = m_fujinetBinaryManager->getBinaryPath();
    QString customPath = settings.value("fujinet/customBinaryPath", "").toString();
    QString binaryPath;
    if (!customPath.isEmpty() && QFile::exists(customPath)) {
        binaryPath = customPath;
    } else if (QFile::exists(bundledPath)) {
        binaryPath = bundledPath;
    } else {
        qDebug() << "FujiNet-PC binary not found - cannot auto-start";
        return;
    }

    // Read remaining FujiNet settings
    int httpPort = settings.value("fujinet/apiPort", 8000).toInt();
    int netsioPort = settings.value("fujinet/netsioPort", 9997).toInt();
    QString sdPath = settings.value("fujinet/sdCardPath", "").toString();
    bool useCustomConfig = settings.value("fujinet/useCustomConfig", false).toBool();
    QString customConfigPath = settings.value("fujinet/customConfigPath", "").toString();

    // Build command-line arguments
    QStringList arguments;

    // HTTP server URL parameter (-u)
    QString httpUrl = QString("http://0.0.0.0:%1").arg(httpPort);
    arguments << "-u" << httpUrl;

    // Config file parameter (-c)
    QString configPath;
    if (useCustomConfig && !customConfigPath.isEmpty() && QFile::exists(customConfigPath)) {
        configPath = customConfigPath;
    } else {
        // Use default config in binary directory
        QFileInfo binaryInfo(binaryPath);
        configPath = binaryInfo.absolutePath() + "/fnconfig.ini";
    }

    // Update config file with NetSIO port before starting
    updateFujiNetConfigFile(configPath, netsioPort);

    // Add config file to arguments (use relative path if default)
    if (useCustomConfig && !customConfigPath.isEmpty() && QFile::exists(customConfigPath)) {
        arguments << "-c" << configPath;
    } else {
        arguments << "-c" << "fnconfig.ini";
    }

    // SD card folder parameter (-s)
    // Empty setting means "platform default" (same as getFujiNetSDPath()), not the legacy
    // relative path "SD" next to the binary — that breaks after updates when the bundle path changes.
    if (sdPath.isEmpty()) {
        if (m_fujinetBinaryManager) {
            sdPath = m_fujinetBinaryManager->getDefaultSDPath();
            QDir defaultDir(sdPath);
            if (!defaultDir.exists()) {
                defaultDir.mkpath(".");
            }
        } else {
            sdPath = QStringLiteral("SD");
        }
    } else if (!QDir(sdPath).exists()) {
        qWarning() << "SD card folder not found:" << sdPath << "- will use saved path anyway";
    }
    arguments << "-s" << sdPath;

    qDebug() << "Starting FujiNet-PC with saved settings:";
    qDebug() << "  HTTP URL:" << httpUrl;
    qDebug() << "  NetSIO Port:" << netsioPort;
    qDebug() << "  Config:" << configPath;
    qDebug() << "  SD Path:" << sdPath;

    m_fujinetProcessManager->start(binaryPath, arguments);

    // Start FujiNet service health check after starting the process
    if (m_fujinetService) {
        QString serverUrl = QString("http://localhost:%1").arg(httpPort);
        m_fujinetService->setServerUrl(serverUrl);
        m_fujinetService->startHealthCheck(3000);
        qDebug() << "Started FujiNet service health check for" << serverUrl;
    }
}

void MainWindow::stopFujiNetViaTCP()
{
    if (!m_fujinetProcessManager) {
        qWarning() << "[TCP] FujiNet process manager not initialized - cannot stop";
        return;
    }

    qDebug() << "[TCP] Stopping FujiNet-PC via TCP command...";
    m_fujinetIntentionalRestart = true;
    if (m_fujinetService) {
        m_fujinetService->stopHealthCheck();
        m_fujinetService->stopDrivePolling();
    }
    m_fujinetProcessManager->stop();
}

void MainWindow::startFujiNetViaTCP()
{
    if (!m_fujinetProcessManager || !m_fujinetBinaryManager) {
        qWarning() << "[TCP] FujiNet managers not initialized - cannot start";
        return;
    }

    qDebug() << "[TCP] Starting FujiNet-PC via TCP command...";
    m_fujinetIntentionalRestart = true;
    startFujiNetWithSavedSettings();
}

void MainWindow::onFujiNetProcessStateChanged(int state)
{
    FujiNetProcessManager::ProcessState processState = static_cast<FujiNetProcessManager::ProcessState>(state);

    switch (processState) {
        case FujiNetProcessManager::NotRunning: {
            int exitCode = m_fujinetProcessManager->getLastExitCode();

            // Exit code 75 = EX_TEMPFAIL = "please restart me" (cold reset)
            // This is the expected behavior when emulator sends cold reset (0xFF)
            if (exitCode == 75) {
                // Use the in-memory m_netSIOEnabled flag rather than re-reading QSettings.
                // Reading QSettings (INI file) inside a nested processEvents() call stack
                // (e.g. during coldBoot()'s spin-loop) can return stale/default values on
                // Windows because the INI file may not yet be flushed from a prior write.
                if (m_netSIOEnabled) {
                    // Restart loop protection: prevent infinite restarts on crashes
                    qint64 now = QDateTime::currentMSecsSinceEpoch();

                    if (m_fujinetFirstRestartTime == 0 || (now - m_fujinetFirstRestartTime) > RESTART_WINDOW_MS) {
                        // First restart or outside restart window - reset counters
                        m_fujinetRestartCount = 1;
                        m_fujinetFirstRestartTime = now;
                    } else {
                        // Within restart window - increment counter
                        m_fujinetRestartCount++;

                        if (m_fujinetRestartCount > MAX_RESTARTS) {
                            qWarning() << "FujiNet-PC restarted" << m_fujinetRestartCount
                                      << "times in" << RESTART_WINDOW_MS << "ms - stopping auto-restart";
                            statusBar()->showMessage("FujiNet-PC restart loop detected - auto-restart disabled", 5000);
                            m_fujinetRestartCount = 0;
                            m_fujinetFirstRestartTime = 0;
                            break; // Exit switch, show stopped message
                        }
                    }

                    qDebug() << "FujiNet-PC exited with code 75 (cold reset request) - auto-restarting..."
                             << "(" << m_fujinetRestartCount << "of" << MAX_RESTARTS << "allowed restarts)";

                    // Use startFujiNetWithSavedSettings() so all configured ports and paths
                    // are applied correctly, and the HTTP health check is (re)started so the
                    // status bar and drive polling reconnect once FujiNet-PC is ready.
                    m_fujinetIntentionalRestart = true;  // suppress disconnect dialog / local-mode switch
                    if (m_emulator) {
                        QMetaObject::invokeMethod(m_emulator, "resetNetSIOClientState", Qt::QueuedConnection);
                    }
                    startFujiNetWithSavedSettings();
                    statusBar()->showMessage("Restarting FujiNet-PC after cold reset...", 2000);
                    return; // Don't show "stopped" message
                }
            }

            if (m_fujinetIntentionalRestart) {
                // Process was force-killed intentionally (Reset button) — don't
                // overwrite the "Restarting..." status message or flash "stopped".
                qDebug() << "FujiNet-PC process exited after intentional force-kill";
                if (m_mediaPeripheralsDock) {
                    FujiNetWidget* fw = m_mediaPeripheralsDock->getFujiNetWidget();
                    if (fw) fw->setFujiNetRunning(false);
                }
                break;
            }
            qDebug() << "FujiNet-PC process stopped";
            statusBar()->showMessage("FujiNet-PC stopped", 3000);
            if (m_mediaPeripheralsDock) {
                FujiNetWidget* fw = m_mediaPeripheralsDock->getFujiNetWidget();
                if (fw) fw->setFujiNetRunning(false);
            }
            break;
        }
        case FujiNetProcessManager::Starting:
            qDebug() << "FujiNet-PC process starting...";
            statusBar()->showMessage("Starting FujiNet-PC...", 3000);
            if (m_mediaPeripheralsDock) {
                FujiNetWidget* fw = m_mediaPeripheralsDock->getFujiNetWidget();
                if (fw) {
                    fw->setFujiNetRunning(true);
                    // WiFi LED will go green once FujiNetService::connected() fires
                }
            }
            break;
        case FujiNetProcessManager::Running:
            qDebug() << "FujiNet-PC process running";
            statusBar()->showMessage("FujiNet-PC started successfully", 3000);
            break;
        case FujiNetProcessManager::Stopping:
            qDebug() << "FujiNet-PC process stopping...";
            statusBar()->showMessage("Stopping FujiNet-PC...", 3000);
            break;
        case FujiNetProcessManager::Error:
            // During intentional force-kill (Reset button), Qt reports a crash exit.
            // Suppress the error message and health-check stop — resetFujiNet() already
            // stopped them, and startFujiNetWithSavedSettings() will restart them.
            if (m_fujinetIntentionalRestart) {
                qDebug() << "FujiNet-PC process exited (intentional force-kill)";
                break;
            }
            qWarning() << "FujiNet-PC process error";
            statusBar()->showMessage("FujiNet-PC error - check console", 5000);
            // Stop health check so it doesn't flood logs with "Connection refused"
            if (m_fujinetService) {
                m_fujinetService->stopHealthCheck();
                m_fujinetService->stopDrivePolling();
            }
            updateFujiNetStatus();
            break;
    }
}

void MainWindow::onNetSIOEnabledChanged(bool enabled)
{
    // Store NetSIO state and update BASIC toggle UI
    m_netSIOEnabled = enabled;
    updateBasicToggleState();

    QSettings settings;
    int launchBehavior = settings.value("fujinet/launchBehavior", 0).toInt(); // 0=Auto, 1=Detect, 2=Manual

    if (enabled) {
        // Switch drives to FujiNet mode
        switchDrivesToFujiNetMode();
        updateStatusBarForDriveMode();

        // Start FujiNet service if connected
        if (m_fujinetService->isConnected()) {
            m_fujinetService->startDrivePolling();
        }

        // Show printer UI and start polling if printer is enabled AND FujiNet is connected
        if (m_fujinetService && m_mediaPeripheralsDock) {
            m_mediaPeripheralsDock->setNetSIOEnabled(true);

            // Printer connection (SSE or polling) is handled automatically by configurePrinter()
            if (m_fujinetService->isConnected()) {
                PrinterWidget* printer = m_mediaPeripheralsDock->getPrinterWidget();
                if (printer && printer->isPrinterEnabled()) {
                    qDebug() << "FujiNet printer already configured, using existing connection";
                }
            }
        }

        // Start FujiNet-PC if not already running (auto-launch mode only)
        if (launchBehavior == 0 && !m_fujinetProcessManager->isRunning()) {
            qDebug() << "NetSIO enabled - auto-starting FujiNet-PC with saved settings...";
            m_fujinetIntentionalRestart = true;  // Suppress disconnect messages during startup
            startFujiNetWithSavedSettings();
        } else {
            qDebug() << "NetSIO enabled but FujiNet-PC already running or not in auto-launch mode";
            // FujiNet-PC is already running - ensure the health check is active so the
            // status bar and drive polling can connect to the HTTP API.
            if (m_fujinetService) {
                QSettings settings;
                int httpPort = settings.value("fujinet/apiPort", 8000).toInt();
                m_fujinetService->setServerUrl(QString("http://localhost:%1").arg(httpPort));
                m_fujinetService->startHealthCheck(3000);
                qDebug() << "Started FujiNet health check for existing process on port" << httpPort;
            }
        }
    } else {
        // Switch drives back to local mode
        switchDrivesToLocalMode();
        updateStatusBarForDriveMode();

        // Stop FujiNet service polling and health checks
        m_fujinetService->stopDrivePolling();
        m_fujinetService->stopHealthCheck();

        // Hide printer UI and stop polling
        if (m_fujinetService && m_mediaPeripheralsDock) {
            m_mediaPeripheralsDock->setNetSIOEnabled(false);
            m_fujinetService->stopPrinterPolling();
            qDebug() << "Stopped FujiNet printer polling and hid printer UI";
        }

        // Stop FujiNet-PC if we started it (auto-launch mode only)
        if (launchBehavior == 0 && m_fujinetProcessManager->isRunning()) {
            qDebug() << "NetSIO disabled - stopping FujiNet-PC...";
            m_fujinetProcessManager->stop();
        }
    }

    // Update status bar to reflect FujiNet state change
    updateFujiNetStatus();
}

void MainWindow::resetFujiNet()
{
    qDebug() << "FujiNet Reset button pressed — force-killing and restarting FujiNet-PC";

    if (!m_fujinetProcessManager) {
        qWarning() << "resetFujiNet: no process manager";
        return;
    }

    statusBar()->showMessage("Restarting FujiNet-PC...", 10000);

    // Mark as intentional so onFujiNetDisconnected() suppresses the error dialog
    m_fujinetIntentionalRestart = true;

    // Stop health checks to avoid spurious disconnect events during restart
    if (m_fujinetService) {
        m_fujinetService->stopHealthCheck();
        m_fujinetService->stopDrivePolling();
    }

    // Update FujiNet widget state
    if (m_mediaPeripheralsDock) {
        FujiNetWidget* fw = m_mediaPeripheralsDock->getFujiNetWidget();
        if (fw) fw->onDisconnected();
    }

    // Force-kill old instance (nearly instant on all platforms)
    m_fujinetProcessManager->forceKill();

    // Reset HTTP connection state so that the next successful health check
    // will re-emit connected() even if m_isConnected was already true.
    if (m_fujinetService) {
        m_fujinetService->resetConnectionState();
    }

    // Clear NetSIO client state: netsio_enabled, fujinet_known, netsio_sync_wait,
    // netsio_cmd_state, and any stale bytes in the FIFO pipe left over from the
    // killed session.  Without this the new FujiNet-PC process inherits dirty state
    // and SIO never recovers — most visible on Linux where forceKill() is a SIGKILL
    // that gives FujiNet-PC no chance to send NETSIO_DEVICE_DISCONNECTED.
    if (m_emulator) {
        QMetaObject::invokeMethod(m_emulator, "resetNetSIOClientState", Qt::QueuedConnection);
    }

    // Delay the restart slightly: on Windows, forceKill() no longer calls waitForFinished()
    // to avoid the nested event loop crash, so the OS may not have released the port yet
    // when we try to bind again. A short delay gives TerminateProcess time to complete.
    QTimer::singleShot(300, this, [this]() {
        startFujiNetWithSavedSettings();
    });

    restoreEmulatorFocus();
}

void MainWindow::swapFujiNetDisks()
{
    qDebug() << "FujiNet Swap button pressed — rotating disk images";
    if (m_fujinetService && m_fujinetService->isConnected()) {
        m_fujinetService->swapDisks();
    } else {
        qWarning() << "swapFujiNetDisks: FujiNet not connected";
    }

    restoreEmulatorFocus();
}

void MainWindow::onFujiNetConnected()
{
    qDebug() << "FujiNet service connected";

    // Clear intentional restart flag and show appropriate message
    if (m_fujinetIntentionalRestart) {
        m_fujinetIntentionalRestart = false;
        statusBar()->showMessage("FujiNet-PC restarted successfully", 3000);
        qDebug() << "Intentional restart completed successfully";
    } else {
        statusBar()->showMessage("Connected to FujiNet-PC", 3000);
    }

    // Get FujiNet settings
    QSettings settings;
    int httpPort = settings.value("fujinet/apiPort", 8000).toInt();

    // Configure FujiNet service
    QString serverUrl = QString("http://localhost:%1").arg(httpPort);
    m_fujinetService->setServerUrl(serverUrl);

    // Switch drives to FujiNet mode and start polling if NetSIO is enabled
    qDebug() << "[onFujiNetConnected] m_netSIOEnabled=" << m_netSIOEnabled;
    if (m_netSIOEnabled) {
        qDebug() << "[onFujiNetConnected] calling switchDrivesToFujiNetMode";
        switchDrivesToFujiNetMode();
        qDebug() << "[onFujiNetConnected] switchDrivesToFujiNetMode returned";
        updateStatusBarForDriveMode();
        qDebug() << "[onFujiNetConnected] calling startDrivePolling";
        m_fujinetService->startDrivePolling();
        qDebug() << "[onFujiNetConnected] startDrivePolling returned";

        // Configure and start printer polling if printer is enabled
        if (m_mediaPeripheralsDock) {
            PrinterWidget* printer = m_mediaPeripheralsDock->getPrinterWidget();
            qDebug() << "[onFujiNetConnected] printer=" << printer
                     << "isPrinterEnabled=" << (printer ? printer->isPrinterEnabled() : false);
            if (printer && printer->isPrinterEnabled()) {
                // Configure the printer on FujiNet-PC (will use SSE or polling fallback automatically)
                QString printerType = printer->getPrinterType();
                m_fujinetService->configurePrinter(printerType, true);
                qDebug() << "Configured FujiNet printer on startup:" << printerType;
                qDebug() << "Printer connection established (SSE with polling fallback)";
            }
        }
    }

    qDebug() << "[onFujiNetConnected] calling updateFujiNetStatus";
    // Update status bar to reflect FujiNet connection state
    updateFujiNetStatus();

    // FujiNet-PC is confirmed up (HTTP health check passed).  If the UDP
    // NETSIO_DEVICE_CONNECTED handshake was missed (e.g. FujiNet-PC was already
    // running before Fujisan opened its socket), force-enable netsio now so
    // that any subsequent cold boot or SIO traffic can reach FujiNet-PC.
    if (m_emulator && m_netSIOEnabled) {
        auto shouldAutoColdBoot = [this]() -> bool {
            if (!m_emulator) {
                return false;
            }

            if (QThread::currentThread() == m_emulator->thread()) {
                return m_emulator->shouldAutoColdBootForFujiNet();
            }

            bool pendingBoot = false;
            QMetaObject::invokeMethod(m_emulator, "shouldAutoColdBootForFujiNet",
                                      Qt::BlockingQueuedConnection,
                                      Q_RETURN_ARG(bool, pendingBoot));
            return pendingBoot;
        };

        const bool pendingFujiNetBoot = shouldAutoColdBoot();
        QMetaObject::invokeMethod(m_emulator, "ensureNetsioEnabled", Qt::QueuedConnection);

        // If the Atari booted before FujiNet-PC was ready (netsio_enabled was 0
        // at initializeWithNetSIOConfig time), auto-cold-boot now so the Atari
        // can actually load from FujiNet.  Skip the recovery boot if NetSIO is
        // already active by the time HTTP becomes ready, which means the first
        // boot is already talking to FujiNet.  Give FujiNet-PC 800 ms to finish
        // its NETSIO setup after the HTTP health check passes.
        if (pendingFujiNetBoot) {
            qDebug() << "[NETSIO] Scheduling auto cold boot — Atari booted before FujiNet was ready";
            QTimer::singleShot(800, this, [this, shouldAutoColdBoot]() {
                if (m_emulator && shouldAutoColdBoot()) {
                    qDebug() << "[NETSIO] Auto cold boot: FujiNet now ready";
                    QMetaObject::invokeMethod(m_emulator, "coldBoot", Qt::QueuedConnection);
                }
            });
        }
    }

    qDebug() << "[onFujiNetConnected] done";
}

void MainWindow::onFujiNetDisconnected()
{
    qDebug() << "FujiNet service disconnected";

    if (!m_fujinetService) {
        return;
    }

    if (QCoreApplication::closingDown()) {
        return;
    }

    // Stop polling
    m_fujinetService->stopDrivePolling();

    // Check if this is an intentional restart or unexpected disconnect
    if (m_fujinetIntentionalRestart) {
        // Intentional restart - suppress error; onFujiNetConnected() will update status
        statusBar()->showMessage("Restarting FujiNet-PC...", 0);  // 0 = stays until cleared
        qDebug() << "Intentional restart in progress - suppressing disconnect error";
        return;
    }

    if (m_netSIOEnabled) {
        // Unexpected disconnect - show error and switch to local mode
        statusBar()->showMessage("Disconnected from FujiNet-PC", 3000);
        switchDrivesToLocalMode();
        updateStatusBarForDriveMode();

        // Show warning that FujiNet disconnected unexpectedly
        QMessageBox::warning(this, "FujiNet Disconnected",
                           "FujiNet-PC has disconnected. Drive operations have been switched back to local mode.\n\n"
                           "Network drives are no longer accessible. You can reconnect by restarting FujiNet-PC "
                           "from the Settings dialog.");
    } else {
        // Not in NetSIO mode
        statusBar()->showMessage("Disconnected from FujiNet-PC", 3000);
    }

    // Update status bar to reflect FujiNet disconnection
    updateFujiNetStatus();
}

void MainWindow::onFujiNetDriveStatusUpdated(const QVector<FujiNetDrive>& drives)
{
    // Update drive widgets with FujiNet status
    if (!m_netSIOEnabled) {
        return;  // Only update if in NetSIO mode
    }

    // Update D1 (toolbar drive)
    if (m_diskDrive1 && drives.size() > 0) {
        m_diskDrive1->updateFromFujiNet(drives[0]);
    }

    // Update D2-D8 (media peripherals dock drives)
    if (m_mediaPeripheralsDock) {
        for (int i = 1; i < drives.size() && i < 8; i++) {
            // Media peripherals dock has drives D3-D8 (indices 2-7)
            // We need to get the drive widget for each
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(i + 1);
            if (driveWidget) {
                driveWidget->updateFromFujiNet(drives[i]);
            }
        }
    }
}

void MainWindow::switchDrivesToFujiNetMode()
{
    qDebug() << "Switching drives to FujiNet mode";

    // Switch D1 (toolbar)
    qDebug() << "[switchDrives] m_diskDrive1=" << (void*)m_diskDrive1;
    if (m_diskDrive1) {
        qDebug() << "[switchDrives] setting D1 to FUJINET";
        m_diskDrive1->setDriveMode(DiskDriveWidget::FUJINET);
        qDebug() << "[switchDrives] D1 done";
    }

    // Switch D2-D8 (media peripherals dock)
    qDebug() << "[switchDrives] m_mediaPeripheralsDock=" << (void*)m_mediaPeripheralsDock;
    if (m_mediaPeripheralsDock) {
        for (int i = 2; i <= 8; i++) {
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(i);
            qDebug() << "[switchDrives] D" << i << "=" << (void*)driveWidget;
            if (driveWidget) {
                driveWidget->setDriveMode(DiskDriveWidget::FUJINET);
                qDebug() << "[switchDrives] D" << i << "done";
            }
        }
    }
    qDebug() << "[switchDrives] complete";
}

void MainWindow::switchDrivesToLocalMode()
{
    qDebug() << "Switching drives to Local mode";

    // Switch D1 (toolbar)
    if (m_diskDrive1) {
        m_diskDrive1->setDriveMode(DiskDriveWidget::LOCAL);
    }

    // Switch D2-D8 (media peripherals dock)
    if (m_mediaPeripheralsDock) {
        for (int i = 2; i <= 8; i++) {
            DiskDriveWidget* driveWidget = m_mediaPeripheralsDock->getDriveWidget(i);
            if (driveWidget) {
                driveWidget->setDriveMode(DiskDriveWidget::LOCAL);
            }
        }
    }
}

void MainWindow::updateStatusBarForDriveMode()
{
    if (m_netSIOEnabled) {
        statusBar()->showMessage("Drives: FujiNet (NetSIO enabled)", 5000);
    } else {
        statusBar()->showMessage("Drives: Local", 3000);
    }
}

QString MainWindow::getFujiNetSDPath() const
{
    QSettings settings;
    QString sdPath = settings.value("fujinet/sdCardPath", "").toString();

    if (!sdPath.isEmpty()) {
        QDir sdDir(sdPath);
        if (!sdDir.exists()) {
            sdDir.mkpath(".");
        }
        return sdPath;
    }

    if (m_fujinetBinaryManager) {
        QString defaultPath = m_fujinetBinaryManager->getDefaultSDPath();
        QDir defaultDir(defaultPath);
        if (!defaultDir.exists()) {
            defaultDir.mkpath(".");
        }
        return defaultPath;
    }

    return QString();
}

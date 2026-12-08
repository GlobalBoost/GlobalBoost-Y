// Copyright (c) 2026 The GlobalBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/miningpage.h>

#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <qt/addresstablemodel.h>
#include <qt/clientmodel.h>
#include <qt/guiutil.h>
#include <qt/platformstyle.h>
#include <qt/walletmodel.h>
#include <univalue.h>

#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QStandardPaths>
#include <QTextCursor>
#include <QVBoxLayout>

#include <thread>

#ifdef WIN32
#include <windows.h>
#endif

namespace {
enum RpcTag { TAG_INFO = 1, TAG_START = 2, TAG_STOP = 3 };

const char* BRAND_BLUE = "#003180";
const char* BRAND_RED = "#E0041C";

MiningController* g_controller = nullptr;

QString JsonArray(const QJsonArray& a)
{
    return QString::fromUtf8(QJsonDocument(a).toJson(QJsonDocument::Compact));
}
} // namespace

// ---------------------------------------------------------------------------
// MiningRpcWorker

void MiningRpcWorker::call(int tag, const QString& method, const QString& params_json)
{
    try {
        UniValue params(UniValue::VARR);
        if (!params.read(params_json.toStdString())) params.setArray();
        const UniValue result = m_node.executeRpc(method.toStdString(), params, "");
        Q_EMIT reply(tag, true, QString::fromStdString(result.write()));
    } catch (const UniValue& e) {
        const UniValue& msg = e["message"];
        Q_EMIT reply(tag, false, QString::fromStdString(msg.isStr() ? msg.get_str() : e.write()));
    } catch (const std::exception& e) {
        Q_EMIT reply(tag, false, QString::fromStdString(e.what()));
    }
}

// ---------------------------------------------------------------------------
// MiningController

MiningController* MiningController::instance(interfaces::Node& node)
{
    if (!g_controller) g_controller = new MiningController(node);
    return g_controller;
}

void MiningController::shutdownInstance()
{
    if (g_controller) g_controller->shutdown();
}

int MiningController::hardwareThreads()
{
    const unsigned n = std::thread::hardware_concurrency();
    return n ? static_cast<int>(n) : 1;
}

MiningController::MiningController(interfaces::Node& node)
    : QObject(qApp), m_node(node)
{
    QSettings s;
    m_mode = s.value("mining/mode", 0).toInt() == 1 ? Pool : Solo;
    m_threads = s.value("mining/threads", std::max(1, hardwareThreads() / 2)).toInt();
    m_address = s.value("mining/address").toString();
    m_poolUrl = s.value("mining/poolUrl").toString();
    m_poolUser = s.value("mining/poolUser").toString();
    m_poolPass = s.value("mining/poolPass", "x").toString();
    m_idleOnly = s.value("mining/idleOnly", false).toBool();
    m_idleMinutes = s.value("mining/idleMinutes", 5).toInt();
    m_autostart = s.value("mining/autostart", false).toBool();

    m_worker = new MiningRpcWorker(node);
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(this, &MiningController::requestRpc, m_worker, &MiningRpcWorker::call, Qt::QueuedConnection);
    connect(m_worker, &MiningRpcWorker::reply, this, &MiningController::onReply, Qt::QueuedConnection);
    m_thread.start();

    connect(&m_pollTimer, &QTimer::timeout, this, &MiningController::poll);
    m_pollTimer.start(2000);
    connect(&m_idleTimer, &QTimer::timeout, this, &MiningController::checkIdle);
    m_idleTimer.start(5000);
    connect(qApp, &QCoreApplication::aboutToQuit, this, &MiningController::shutdown);

    m_stats.state = tr("Stopped");
    poll();
    if (m_autostart && (m_mode == Pool ? !m_poolUrl.isEmpty() : !m_address.isEmpty())) {
        addLog(tr("Starting automatically (\"Start mining when the wallet opens\" is on)."));
        QTimer::singleShot(3000, this, [this] { if (!m_shutdown) start(); });
    }
}

MiningController::~MiningController()
{
    shutdown();
    if (g_controller == this) g_controller = nullptr;
}

void MiningController::shutdown()
{
    if (m_shutdown) return;
    m_shutdown = true;
    m_pollTimer.stop();
    m_idleTimer.stop();
    stopPool();
    m_thread.quit();
    m_thread.wait();
    // The node stops its built-in miner itself during shutdown.
}

void MiningController::setSettings(Mode mode, int threads, const QString& address, const QString& pool_url,
                                   const QString& pool_user, const QString& pool_pass, bool idle_only,
                                   int idle_minutes, bool autostart)
{
    m_mode = mode;
    m_threads = std::max(1, threads);
    m_address = address.trimmed();
    m_poolUrl = pool_url.trimmed();
    m_poolUser = pool_user.trimmed();
    m_poolPass = pool_pass;
    m_idleOnly = idle_only;
    m_idleMinutes = std::max(1, idle_minutes);
    m_autostart = autostart;
    saveSettings();
}

void MiningController::saveSettings()
{
    QSettings s;
    s.setValue("mining/mode", int(m_mode));
    s.setValue("mining/threads", m_threads);
    s.setValue("mining/address", m_address);
    s.setValue("mining/poolUrl", m_poolUrl);
    s.setValue("mining/poolUser", m_poolUser);
    s.setValue("mining/poolPass", m_poolPass);
    s.setValue("mining/idleOnly", m_idleOnly);
    s.setValue("mining/idleMinutes", m_idleMinutes);
    s.setValue("mining/autostart", m_autostart);
}

void MiningController::emitStats()
{
    m_stats.active = m_active;
    Q_EMIT statsChanged();
}

void MiningController::addLog(const QString& line)
{
    const QString stamped = QDateTime::currentDateTime().toString("HH:mm:ss ") + line;
    m_log.append(stamped);
    while (m_log.size() > 300) m_log.removeFirst();
    Q_EMIT logLine(stamped);
}

void MiningController::start()
{
    if (m_shutdown) return;
    m_wants = true;
    m_stats.accepted = m_stats.rejected = 0;
    applyRunState();
}

void MiningController::stop()
{
    m_wants = false;
    applyRunState();
}

void MiningController::applyRunState()
{
    bool should_run = m_wants;
    m_stats.paused = false;
    if (m_wants && m_idleOnly) {
        const int idle = idleSeconds();
        if (idle >= 0 && idle < m_idleMinutes * 60) {
            should_run = false;
            m_stats.paused = true;
        }
    }
    // Mode switched while running: stop the old one first.
    if (m_active && (!should_run || m_activeMode != m_mode)) {
        if (m_activeMode == Solo) stopSolo(); else stopPool();
        m_active = false;
    }
    if (should_run && !m_active) {
        m_activeMode = m_mode;
        m_active = true;
        if (m_mode == Solo) startSolo(); else startPool();
    }
    if (m_stats.paused) m_stats.state = tr("Paused while you use the computer");
    else if (!m_active) m_stats.state = tr("Stopped");
    emitStats();
}

void MiningController::checkIdle()
{
    if (m_wants && m_idleOnly) applyRunState();
}

int MiningController::idleSeconds()
{
#ifdef WIN32
    LASTINPUTINFO lii;
    lii.cbSize = sizeof(lii);
    if (!GetLastInputInfo(&lii)) return -1;
    return static_cast<int>((GetTickCount() - lii.dwTime) / 1000);
#else
    return -1;
#endif
}

QString MiningController::minerExecutable()
{
#ifdef WIN32
    const QString name = QStringLiteral("bsty-miner.exe");
#else
    const QString name = QStringLiteral("bsty-miner");
#endif
    const QDir app_dir(QCoreApplication::applicationDirPath());
    const QStringList candidates{app_dir.filePath(name), app_dir.filePath("../" + name), app_dir.filePath("../src/" + name)};
    for (const QString& c : candidates) {
        const QFileInfo fi(c);
        if (fi.exists() && fi.isExecutable()) return fi.canonicalFilePath();
    }
    return QStandardPaths::findExecutable(name);
}

void MiningController::startSolo()
{
    m_soloStopping = false;
    m_stats.state = tr("Starting...");
    addLog(tr("Solo mining with %1 thread(s), paying to %2").arg(m_threads).arg(m_address));
    QJsonArray a;
    a.append(true);
    a.append(m_threads);
    a.append(m_address);
    Q_EMIT requestRpc(TAG_START, "setgenerate", JsonArray(a));
}

void MiningController::stopSolo()
{
    m_soloStopping = true;
    addLog(tr("Stopping solo mining"));
    QJsonArray a;
    a.append(false);
    Q_EMIT requestRpc(TAG_STOP, "setgenerate", JsonArray(a));
}

void MiningController::startPool()
{
    const QString exe = minerExecutable();
    if (exe.isEmpty()) {
        m_active = false;
        m_wants = false;
        Q_EMIT errorMessage(tr("The pool miner (bsty-miner) was not found next to the wallet. Reinstall the wallet or use solo mining."));
        return;
    }
    QString url = m_poolUrl;
    if (!url.contains("://")) url = "stratum+tcp://" + url;
    const QString user = m_poolUser.isEmpty() ? m_address : m_poolUser;
    QStringList args{"-a", "yescrypt", "-o", url, "-u", user, "-p", m_poolPass.isEmpty() ? QStringLiteral("x") : m_poolPass,
                     "-t", QString::number(m_threads), "--cpu-priority", "1", "--print-interval", "10",
                     "--no-color", "--no-console"};
    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
#ifdef WIN32
    m_process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments* a) {
        a->flags |= CREATE_NO_WINDOW;
    });
#endif
    connect(m_process, &QProcess::readyReadStandardOutput, this, &MiningController::onProcessOutput);
    connect(m_process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, &MiningController::onProcessFinished);
    m_procBuffer.clear();
    m_stats.hashrate = 0;
    m_stats.state = tr("Connecting to pool...");
    addLog(tr("Pool mining with %1 thread(s) on %2 as %3").arg(m_threads).arg(url, user));
    m_process->start(exe, args);
}

void MiningController::stopPool()
{
    if (!m_process) return;
    QProcess* p = m_process;
    m_process = nullptr;
    p->disconnect(this);
    if (p->state() != QProcess::NotRunning) {
        p->terminate();
        if (!p->waitForFinished(3000)) {
            p->kill();
            p->waitForFinished(2000);
        }
    }
    p->deleteLater();
    m_stats.hashrate = 0;
    if (!m_shutdown) addLog(tr("Pool miner stopped"));
}

void MiningController::onProcessOutput()
{
    if (!m_process) return;
    m_procBuffer += QString::fromLocal8Bit(m_process->readAllStandardOutput());
    static const QRegularExpression re_rate(R"(Hashrate ([0-9.]+) (H|kH|MH)/s)");
    static const QRegularExpression re_acc(R"(accepted: (\d+)/(\d+))");
    static const QRegularExpression re_rej(R"(rejected: (\d+)/(\d+))");
    static const QRegularExpression re_bench(R"(Benchmark result: ([0-9.]+) (H|kH|MH)/s)");
    static const QRegularExpression re_ts(R"(^\[[0-9-]+ [0-9:]+\] )");
    int nl;
    while ((nl = m_procBuffer.indexOf('\n')) >= 0) {
        QString line = m_procBuffer.left(nl).trimmed();
        m_procBuffer.remove(0, nl + 1);
        if (line.isEmpty()) continue;
        line.remove(re_ts);
        QRegularExpressionMatch m = re_rate.match(line);
        if (!m.hasMatch()) m = re_bench.match(line);
        if (m.hasMatch()) {
            double v = m.captured(1).toDouble();
            if (m.captured(2) == "kH") v *= 1e3;
            if (m.captured(2) == "MH") v *= 1e6;
            m_stats.hashrate = v;
            m_stats.state = tr("Mining on pool");
        }
        m = re_acc.match(line);
        if (m.hasMatch()) {
            m_stats.accepted = m.captured(1).toULongLong();
            m_stats.rejected = m.captured(2).toULongLong() - m_stats.accepted;
            m_stats.state = tr("Mining on pool");
        }
        m = re_rej.match(line);
        if (m.hasMatch()) {
            m_stats.accepted = m.captured(1).toULongLong();
            m_stats.rejected = m.captured(2).toULongLong() - m_stats.accepted;
        }
        if (line.contains("Hash code path:")) {
            const int i = line.indexOf("Hash code path:") + 15;
            m_stats.codePath = line.mid(i).section('(', 0, 0).trimmed();
            const int j = line.indexOf("SHA-256:");
            if (j >= 0) m_stats.shaPath = line.mid(j + 8).section(',', 0, 0).trimmed();
        }
        if (line.contains("Authorized as")) m_stats.state = tr("Mining on pool");
        if (line.contains("Connecting to")) m_stats.state = tr("Connecting to pool...");
        if (line.contains("Retrying in")) m_stats.state = tr("Pool unreachable, retrying...");
        addLog(line);
    }
    emitStats();
}

void MiningController::onProcessFinished(int exit_code, QProcess::ExitStatus status)
{
    Q_UNUSED(status);
    if (!m_process) return;
    onProcessOutput();
    addLog(tr("Pool miner exited (code %1)").arg(exit_code));
    m_process->deleteLater();
    m_process = nullptr;
    m_active = false;
    m_wants = false;
    m_stats.hashrate = 0;
    m_stats.state = tr("Stopped");
    Q_EMIT errorMessage(tr("The pool miner stopped (exit code %1). Check the pool address, user and password, and see the log below.").arg(exit_code));
    emitStats();
}

void MiningController::poll()
{
    if (m_shutdown) return;
    Q_EMIT requestRpc(TAG_INFO, "getmininginfo", "[]");
}

void MiningController::onReply(int tag, bool ok, const QString& result)
{
    if (m_shutdown) return;
    if (!ok) {
        if (tag == TAG_START) {
            m_active = false;
            m_wants = false;
            m_stats.state = tr("Stopped");
            addLog(tr("Could not start: %1").arg(result));
            Q_EMIT errorMessage(tr("Could not start solo mining: %1").arg(result));
            emitStats();
        }
        return;
    }
    if (tag != TAG_INFO) {
        poll();
        return;
    }
    const QJsonObject info = QJsonDocument::fromJson(result.toUtf8()).object();
    m_stats.difficulty = info.value("difficulty").toDouble();
    m_stats.networkHashps = info.value("networkhashps").toDouble();
    m_stats.blocks = info.value("blocks").toInt();
    m_stats.chain = info.value("chain").toString();
    const QJsonObject im = info.value("internalminer").toObject();
    const bool solo_running = im.value("generate").toBool();
    if (m_active && m_activeMode == Solo) {
        const quint64 found = static_cast<quint64>(im.value("blocksfound").toDouble());
        if (found > m_stats.blocksFound) {
            addLog(tr("Found block %1! The reward can be spent after 100 confirmations.")
                       .arg(im.value("lastblockheight").toInt()));
        }
        m_stats.blocksFound = found;
        m_stats.lastBlockHeight = im.value("lastblockheight").toInt(-1);
        m_stats.hashrate = im.value("hashespersec").toDouble();
        m_stats.codePath = im.value("codepath").toString();
        m_stats.shaPath = im.value("sha256").toString();
        const QString st = im.value("state").toString();
        if (st == "mining") m_stats.state = tr("Mining (solo)");
        else if (st == "waiting for peers") m_stats.state = tr("Waiting for network connections");
        else if (st == "waiting for chain sync") m_stats.state = tr("Waiting for the blockchain to sync");
        else if (st.startsWith("error")) m_stats.state = st;
        else if (!st.isEmpty()) m_stats.state = st;
        if (!solo_running && !m_soloStopping) {
            // Stopped from the console or RPC.
            m_active = false;
            m_wants = false;
            m_stats.hashrate = 0;
            m_stats.state = st.startsWith("error") ? st : tr("Stopped");
        }
    } else if (!m_active && solo_running && !m_soloStopping) {
        // Started from the console (setgenerate) or with -gen: reflect it.
        m_wants = true;
        m_active = true;
        m_activeMode = Solo;
        m_mode = Solo;
        m_threads = im.value("genproclimit").toInt();
        m_address = im.value("address").toString();
    }
    if (!solo_running) m_soloStopping = false;
    emitStats();
}

// ---------------------------------------------------------------------------
// MiningPage

MiningPage::MiningPage(const PlatformStyle* platform_style, QWidget* parent)
    : QWidget(parent), m_platformStyle(platform_style)
{
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    outer->addWidget(scroll);
    auto* content = new QWidget(scroll);
    scroll->setWidget(content);
    auto* root = new QVBoxLayout(content);

    // Header
    auto* header = new QHBoxLayout();
    auto* logo = new QLabel(content);
    logo->setPixmap(QPixmap(":/icons/globalboost").scaled(56, 56, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    header->addWidget(logo);
    auto* title_box = new QVBoxLayout();
    auto* title = new QLabel(tr("Mine GlobalBoost (BSTY)"), content);
    title->setStyleSheet(QString("font-size: 18pt; font-weight: bold; color: %1;").arg(BRAND_BLUE));
    auto* subtitle = new QLabel(tr("Use this computer's processor to help secure the GlobalBoost network and earn BSTY."), content);
    subtitle->setWordWrap(true);
    title_box->addWidget(title);
    title_box->addWidget(subtitle);
    header->addLayout(title_box, 1);
    root->addLayout(header);

    // Mode
    auto* mode_box = new QGroupBox(tr("How do you want to mine?"), content);
    auto* mode_layout = new QVBoxLayout(mode_box);
    m_soloRadio = new QRadioButton(tr("Solo: mine whole blocks straight to this wallet"), mode_box);
    auto* solo_note = new QLabel(tr("You keep the full block reward each time your computer finds a block. With a small share of the network's hashrate this can take a long time, so payouts are lumpy."), mode_box);
    solo_note->setWordWrap(true);
    solo_note->setIndent(22);
    m_poolRadio = new QRadioButton(tr("Pool: share the work with a mining pool"), mode_box);
    auto* pool_note = new QLabel(tr("Smaller, steadier payouts from the pool. Uses the bundled bsty-miner."), mode_box);
    pool_note->setWordWrap(true);
    pool_note->setIndent(22);
    mode_layout->addWidget(m_soloRadio);
    mode_layout->addWidget(solo_note);
    mode_layout->addWidget(m_poolRadio);
    mode_layout->addWidget(pool_note);
    root->addWidget(mode_box);

    // Settings
    auto* settings_box = new QGroupBox(tr("Settings"), content);
    auto* grid = new QGridLayout(settings_box);
    int row = 0;
    grid->addWidget(new QLabel(tr("CPU threads:"), settings_box), row, 0);
    m_threadsSpin = new QSpinBox(settings_box);
    m_threadsSpin->setRange(1, std::max(1, MiningController::hardwareThreads()));
    auto* threads_row = new QHBoxLayout();
    threads_row->addWidget(m_threadsSpin);
    m_threadsHint = new QLabel(tr("of %1. Fewer threads keep the computer cooler and more responsive.").arg(MiningController::hardwareThreads()), settings_box);
    m_threadsHint->setWordWrap(true);
    threads_row->addWidget(m_threadsHint, 1);
    grid->addLayout(threads_row, row++, 1);

    grid->addWidget(new QLabel(tr("Payout address:"), settings_box), row, 0);
    auto* addr_row = new QHBoxLayout();
    m_addressEdit = new QLineEdit(settings_box);
    m_addressEdit->setPlaceholderText(tr("Click \"New address\" to create one in this wallet"));
    m_addressEdit->setFont(GUIUtil::fixedPitchFont());
    m_newAddressButton = new QPushButton(tr("New address"), settings_box);
    m_newAddressButton->setToolTip(tr("Create a new receiving address in this wallet, labelled \"Mining\""));
    addr_row->addWidget(m_addressEdit, 1);
    addr_row->addWidget(m_newAddressButton);
    grid->addLayout(addr_row, row++, 1);

    m_poolBox = new QWidget(settings_box);
    auto* pool_grid = new QGridLayout(m_poolBox);
    pool_grid->setContentsMargins(0, 0, 0, 0);
    pool_grid->addWidget(new QLabel(tr("Pool address:"), m_poolBox), 0, 0);
    m_poolUrlEdit = new QLineEdit(m_poolBox);
    m_poolUrlEdit->setPlaceholderText(tr("stratum+tcp://pool.example.com:3333 (from your pool's \"getting started\" page)"));
    pool_grid->addWidget(m_poolUrlEdit, 0, 1);
    pool_grid->addWidget(new QLabel(tr("Worker / user:"), m_poolBox), 1, 0);
    m_poolUserEdit = new QLineEdit(m_poolBox);
    m_poolUserEdit->setPlaceholderText(tr("Usually your payout address, optionally .workername (default: payout address)"));
    pool_grid->addWidget(m_poolUserEdit, 1, 1);
    pool_grid->addWidget(new QLabel(tr("Password:"), m_poolBox), 2, 0);
    m_poolPassEdit = new QLineEdit(m_poolBox);
    m_poolPassEdit->setPlaceholderText(tr("x (or pool options such as c=BSTY)"));
    pool_grid->addWidget(m_poolPassEdit, 2, 1);
    pool_grid->setColumnStretch(1, 1);
    grid->addWidget(m_poolBox, row++, 0, 1, 2);

    auto* idle_row = new QHBoxLayout();
    m_idleCheck = new QCheckBox(tr("Only mine when the computer is idle for"), settings_box);
    m_idleMinutesSpin = new QSpinBox(settings_box);
    m_idleMinutesSpin->setRange(1, 240);
    m_idleMinutesSpin->setSuffix(tr(" min"));
    idle_row->addWidget(m_idleCheck);
    idle_row->addWidget(m_idleMinutesSpin);
    idle_row->addStretch(1);
    grid->addLayout(idle_row, row++, 0, 1, 2);
    if (MiningController::idleSeconds() < 0) {
        m_idleCheck->setEnabled(false);
        m_idleMinutesSpin->setEnabled(false);
        m_idleCheck->setToolTip(tr("Idle detection is available on Windows."));
    }
    m_autostartCheck = new QCheckBox(tr("Start mining when the wallet opens"), settings_box);
    grid->addWidget(m_autostartCheck, row++, 0, 1, 2);
    grid->setColumnStretch(1, 1);
    root->addWidget(settings_box);

    // Start/stop
    m_startButton = new QPushButton(tr("Start mining"), content);
    m_startButton->setMinimumHeight(40);
    m_startButton->setStyleSheet(QString("QPushButton { background-color: %1; color: white; font-weight: bold; border-radius: 6px; padding: 6px 24px; }"
                                         "QPushButton:disabled { background-color: #9aa5b8; }").arg(BRAND_BLUE));
    auto* start_row = new QHBoxLayout();
    start_row->addWidget(m_startButton);
    start_row->addStretch(1);
    root->addLayout(start_row);

    // Status
    auto* status_box = new QGroupBox(tr("Status"), content);
    auto* sg = new QGridLayout(status_box);
    auto add_row = [&](int r, const QString& name, QLabel*& value, QLabel** name_label = nullptr) {
        auto* n = new QLabel(name, status_box);
        value = new QLabel("-", status_box);
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        value->setWordWrap(true);
        sg->addWidget(n, r, 0, Qt::AlignTop);
        sg->addWidget(value, r, 1);
        if (name_label) *name_label = n;
    };
    add_row(0, tr("State:"), m_stateValue);
    add_row(1, tr("Your hashrate:"), m_hashrateValue);
    add_row(2, tr("Engine:"), m_engineValue);
    add_row(3, tr("Network:"), m_networkValue);
    add_row(4, tr("Time to find a block:"), m_estimateValue, &m_estimateLabel);
    add_row(5, tr("Results:"), m_resultValue, &m_resultLabel);
    sg->setColumnStretch(1, 1);
    m_hashrateValue->setStyleSheet(QString("font-size: 14pt; font-weight: bold; color: %1;").arg(BRAND_RED));
    root->addWidget(status_box);

    auto* note = new QLabel(tr("Mined BSTY appears as immature balance and can be spent after 100 confirmations. Mining uses a lot of power and heat; laptops may slow down to stay cool."), content);
    note->setWordWrap(true);
    note->setStyleSheet("color: gray;");
    root->addWidget(note);

    auto* log_box = new QGroupBox(tr("Log"), content);
    auto* log_layout = new QVBoxLayout(log_box);
    m_logView = new QPlainTextEdit(log_box);
    m_logView->setReadOnly(true);
    m_logView->setMaximumBlockCount(300);
    m_logView->setMinimumHeight(140);
    m_logView->setFont(GUIUtil::fixedPitchFont());
    log_layout->addWidget(m_logView);
    root->addWidget(log_box, 1);

    connect(m_soloRadio, &QRadioButton::toggled, this, &MiningPage::onModeChanged);
    connect(m_startButton, &QPushButton::clicked, this, &MiningPage::onStartStop);
    connect(m_newAddressButton, &QPushButton::clicked, this, &MiningPage::onNewAddress);
    for (QLineEdit* e : {m_addressEdit, m_poolUrlEdit, m_poolUserEdit, m_poolPassEdit}) {
        connect(e, &QLineEdit::editingFinished, this, &MiningPage::onSettingEdited);
    }
    connect(m_threadsSpin, qOverload<int>(&QSpinBox::valueChanged), this, &MiningPage::onSettingEdited);
    connect(m_idleMinutesSpin, qOverload<int>(&QSpinBox::valueChanged), this, &MiningPage::onSettingEdited);
    connect(m_idleCheck, &QCheckBox::toggled, this, &MiningPage::onSettingEdited);
    connect(m_autostartCheck, &QCheckBox::toggled, this, &MiningPage::onSettingEdited);

    m_soloRadio->setChecked(true);
    onModeChanged();
    setEnabled(false);   // until the node is ready
}

void MiningPage::setClientModel(ClientModel* client_model)
{
    m_clientModel = client_model;
    if (!client_model) {
        if (m_controller) disconnect(m_controller, nullptr, this, nullptr);
        m_controller = nullptr;
        setEnabled(false);
        return;
    }
    m_controller = MiningController::instance(client_model->node());
    connect(m_controller, &MiningController::statsChanged, this, &MiningPage::refresh);
    connect(m_controller, &MiningController::logLine, this, &MiningPage::onLogLine);
    connect(m_controller, &MiningController::errorMessage, this, &MiningPage::onError);
    for (const QString& l : m_controller->log()) m_logView->appendPlainText(l);
    m_logView->moveCursor(QTextCursor::End);
    loadFromController();
    setEnabled(true);
    refresh();
}

void MiningPage::setWalletModel(WalletModel* wallet_model)
{
    m_walletModel = wallet_model;
    m_newAddressButton->setEnabled(wallet_model != nullptr);
}

void MiningPage::loadFromController()
{
    if (!m_controller) return;
    m_loading = true;
    (m_controller->mode() == MiningController::Pool ? m_poolRadio : m_soloRadio)->setChecked(true);
    m_threadsSpin->setValue(std::min(m_threadsSpin->maximum(), m_controller->threads()));
    m_addressEdit->setText(m_controller->address());
    m_poolUrlEdit->setText(m_controller->poolUrl());
    m_poolUserEdit->setText(m_controller->poolUser());
    m_poolPassEdit->setText(m_controller->poolPass());
    m_idleCheck->setChecked(m_controller->idleOnly());
    m_idleMinutesSpin->setValue(m_controller->idleMinutes());
    m_autostartCheck->setChecked(m_controller->autostart());
    m_loading = false;
    onModeChanged();
}

void MiningPage::onSettingEdited()
{
    if (m_loading || !m_controller) return;
    m_controller->setSettings(m_poolRadio->isChecked() ? MiningController::Pool : MiningController::Solo,
                              m_threadsSpin->value(), m_addressEdit->text(), m_poolUrlEdit->text(),
                              m_poolUserEdit->text(), m_poolPassEdit->text(), m_idleCheck->isChecked(),
                              m_idleMinutesSpin->value(), m_autostartCheck->isChecked());
}

void MiningPage::onModeChanged()
{
    const bool pool = m_poolRadio->isChecked();
    m_poolBox->setVisible(pool);
    m_estimateLabel->setVisible(!pool);
    m_estimateValue->setVisible(!pool);
    onSettingEdited();
    refresh();
}

bool MiningPage::ensureAddress()
{
    if (!m_addressEdit->text().trimmed().isEmpty()) {
        if (m_walletModel && !m_walletModel->validateAddress(m_addressEdit->text().trimmed())) {
            QMessageBox::warning(this, tr("Mining"), tr("The payout address is not a valid GlobalBoost address."));
            return false;
        }
        return true;
    }
    if (!m_walletModel) return false;
    onNewAddress();
    return !m_addressEdit->text().trimmed().isEmpty();
}

void MiningPage::onNewAddress()
{
    if (!m_walletModel) return;
    const OutputType type = m_walletModel->wallet().getDefaultAddressType();
    const QString address = m_walletModel->getAddressTableModel()->addRow(AddressTableModel::Receive, tr("Mining"), "", type);
    if (address.isEmpty()) {
        QString why = tr("Could not create a new address.");
        switch (m_walletModel->getAddressTableModel()->getEditStatus()) {
        case AddressTableModel::WALLET_UNLOCK_FAILURE: why = tr("Could not unlock the wallet to create a new address."); break;
        case AddressTableModel::KEY_GENERATION_FAILURE: why = tr("Could not generate a new key. Unlock the wallet and try again."); break;
        default: break;
        }
        QMessageBox::warning(this, tr("Mining"), why);
        return;
    }
    m_addressEdit->setText(address);
    onSettingEdited();
}

void MiningPage::onStartStop()
{
    if (!m_controller) return;
    if (m_controller->wantsMining()) {
        m_controller->stop();
        return;
    }
    onSettingEdited();
    if (m_poolRadio->isChecked()) {
        if (m_poolUrlEdit->text().trimmed().isEmpty()) {
            QMessageBox::information(this, tr("Mining"), tr("Enter the pool address first (for example stratum+tcp://pool.example.com:3333)."));
            return;
        }
        if (m_poolUserEdit->text().trimmed().isEmpty() && !ensureAddress()) return;
    } else if (!ensureAddress()) {
        return;
    }
    onSettingEdited();
    m_controller->start();
}

void MiningPage::onLogLine(const QString& line)
{
    // Follow the newest line unless the user has scrolled up to read older ones.
    QScrollBar* bar = m_logView->verticalScrollBar();
    const bool follow = bar->value() >= bar->maximum() - 2;
    m_logView->appendPlainText(line);
    if (follow) bar->setValue(bar->maximum());
}

void MiningPage::onError(const QString& text)
{
    if (isVisible()) QMessageBox::warning(this, tr("Mining"), text);
}

QString MiningPage::formatHashrate(double hps)
{
    if (hps >= 1e9) return QString("%1 GH/s").arg(hps / 1e9, 0, 'f', 2);
    if (hps >= 1e6) return QString("%1 MH/s").arg(hps / 1e6, 0, 'f', 2);
    if (hps >= 1e3) return QString("%1 kH/s").arg(hps / 1e3, 0, 'f', 2);
    return QString("%1 H/s").arg(hps, 0, 'f', 0);
}

QString MiningPage::formatDuration(double s)
{
    if (s < 60) return tr("less than a minute");
    if (s < 120) return tr("about a minute");
    if (s < 2 * 3600) return tr("about %n minute(s)", "", int(s / 60));
    if (s < 2 * 86400) return tr("about %n hour(s)", "", int(s / 3600));
    if (s < 60 * 86400) return tr("about %n day(s)", "", int(s / 86400));
    if (s < 2 * 365 * 86400) return tr("about %n month(s)", "", int(s / (30 * 86400)));
    return tr("more than a year");
}

void MiningPage::refresh()
{
    if (!m_controller) return;
    const MiningController::Stats& st = m_controller->stats();
    const bool wants = m_controller->wantsMining();
    m_startButton->setText(wants ? tr("Stop mining") : tr("Start mining"));
    m_startButton->setStyleSheet(QString("QPushButton { background-color: %1; color: white; font-weight: bold; border-radius: 6px; padding: 6px 24px; }"
                                         "QPushButton:disabled { background-color: #9aa5b8; }").arg(wants ? BRAND_RED : BRAND_BLUE));
    for (QWidget* w : std::initializer_list<QWidget*>{m_soloRadio, m_poolRadio, m_threadsSpin, m_addressEdit, m_newAddressButton,
                                                      m_poolUrlEdit, m_poolUserEdit, m_poolPassEdit}) {
        w->setEnabled(!wants);
    }
    if (!wants) m_newAddressButton->setEnabled(m_walletModel != nullptr);

    m_stateValue->setText(st.state);
    m_hashrateValue->setText(st.active ? formatHashrate(st.hashrate) : QStringLiteral("-"));
    if (!st.codePath.isEmpty()) {
        m_engineValue->setText(tr("Optimized yescrypt, %1 code path, SHA-256: %2").arg(st.codePath, st.shaPath.isEmpty() ? tr("portable") : st.shaPath));
    } else {
        m_engineValue->setText(tr("Optimized yescrypt (code path chosen when mining starts)"));
    }
    if (st.blocks > 0) {
        m_networkValue->setText(tr("Block %1, difficulty %2, network hashrate %3")
                                    .arg(st.blocks)
                                    .arg(st.difficulty, 0, 'g', 6)
                                    .arg(formatHashrate(st.networkHashps)));
    }
    const bool pool = m_poolRadio->isChecked();
    if (!pool) {
        // Expected hashes per block is difficulty * 2^32.
        const double rate = st.hashrate > 0 ? st.hashrate : 0;
        if (rate > 0 && st.difficulty > 0) {
            m_estimateValue->setText(tr("%1 on average at your current hashrate (it is random: it can be much sooner or later)")
                                         .arg(formatDuration(st.difficulty * 4294967296.0 / rate)));
        } else {
            m_estimateValue->setText(tr("shown once mining starts"));
        }
        m_resultLabel->setText(tr("Blocks found:"));
        m_resultValue->setText(st.lastBlockHeight >= 0 ? tr("%1 (last at block %2)").arg(st.blocksFound).arg(st.lastBlockHeight)
                                                       : QString::number(st.blocksFound));
    } else {
        m_resultLabel->setText(tr("Shares:"));
        const quint64 total = st.accepted + st.rejected;
        m_resultValue->setText(tr("%1 accepted, %2 rejected%3").arg(st.accepted).arg(st.rejected)
                                   .arg(total ? QString(" (%1%)").arg(100.0 * st.accepted / total, 0, 'f', 1) : QString()));
    }
}

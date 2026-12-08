// Copyright (c) 2026 The GlobalBoost developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef GLOBALBOOST_QT_MININGPAGE_H
#define GLOBALBOOST_QT_MININGPAGE_H

#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QWidget>

class ClientModel;
class PlatformStyle;
class WalletModel;

namespace interfaces {
class Node;
}

QT_BEGIN_NAMESPACE
class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QRadioButton;
class QSpinBox;
class QWidget;
QT_END_NAMESPACE

/** Runs RPC calls for the Mining page off the GUI thread. */
class MiningRpcWorker : public QObject
{
    Q_OBJECT
public:
    explicit MiningRpcWorker(interfaces::Node& node) : m_node(node) {}
public Q_SLOTS:
    void call(int tag, const QString& method, const QString& params_json);
Q_SIGNALS:
    void reply(int tag, bool ok, const QString& result);
private:
    interfaces::Node& m_node;
};

/**
 * Owns the mining session for the whole application (shared by the Mining
 * page of every open wallet): solo mining through the node's built-in miner
 * (setgenerate RPC) or pool mining through the bundled bsty-miner process,
 * plus the "mine only when idle" logic and saved settings.
 */
class MiningController : public QObject
{
    Q_OBJECT
public:
    enum Mode { Solo = 0, Pool = 1 };

    struct Stats {
        bool active{false};        //!< hashing right now
        bool paused{false};        //!< user wants mining, paused while the PC is in use
        QString state;             //!< human readable state
        double hashrate{0};
        QString codePath;
        QString shaPath;
        double difficulty{0};
        double networkHashps{0};
        int blocks{0};
        QString chain;
        quint64 blocksFound{0};
        int lastBlockHeight{-1};
        quint64 accepted{0};
        quint64 rejected{0};
    };

    static MiningController* instance(interfaces::Node& node);
    /** Stop everything before the node shuts down. Safe to call twice. */
    static void shutdownInstance();

    Mode mode() const { return m_mode; }
    int threads() const { return m_threads; }
    QString address() const { return m_address; }
    QString poolUrl() const { return m_poolUrl; }
    QString poolUser() const { return m_poolUser; }
    QString poolPass() const { return m_poolPass; }
    bool idleOnly() const { return m_idleOnly; }
    int idleMinutes() const { return m_idleMinutes; }
    bool autostart() const { return m_autostart; }
    void setSettings(Mode mode, int threads, const QString& address, const QString& pool_url,
                     const QString& pool_user, const QString& pool_pass, bool idle_only,
                     int idle_minutes, bool autostart);

    bool wantsMining() const { return m_wants; }
    void start();
    void stop();
    const Stats& stats() const { return m_stats; }
    QStringList log() const { return m_log; }

    /** Seconds since the last keyboard/mouse input, or -1 if not supported here. */
    static int idleSeconds();
    /** Full path of the bundled bsty-miner executable, or empty. */
    static QString minerExecutable();
    static int hardwareThreads();

Q_SIGNALS:
    void statsChanged();
    void logLine(const QString& line);
    void errorMessage(const QString& text);
    void requestRpc(int tag, const QString& method, const QString& params_json);

private Q_SLOTS:
    void onReply(int tag, bool ok, const QString& result);
    void poll();
    void checkIdle();
    void onProcessOutput();
    void onProcessFinished(int exit_code, QProcess::ExitStatus status);

private:
    explicit MiningController(interfaces::Node& node);
    ~MiningController();
    void shutdown();
    void applyRunState();
    void startSolo();
    void stopSolo();
    void startPool();
    void stopPool();
    void addLog(const QString& line);
    void emitStats();
    void saveSettings();

    interfaces::Node& m_node;
    QThread m_thread;
    MiningRpcWorker* m_worker{nullptr};
    QProcess* m_process{nullptr};
    QTimer m_pollTimer;
    QTimer m_idleTimer;
    bool m_shutdown{false};

    Mode m_mode{Solo};
    int m_threads{1};
    QString m_address;
    QString m_poolUrl;
    QString m_poolUser;
    QString m_poolPass;
    bool m_idleOnly{false};
    int m_idleMinutes{5};
    bool m_autostart{false};

    bool m_wants{false};       //!< user pressed Start
    bool m_active{false};      //!< mining is actually running
    Mode m_activeMode{Solo};
    bool m_soloStopping{false};
    Stats m_stats;
    QStringList m_log;
    QString m_procBuffer;
};

/** The "Mining" tab of a wallet. */
class MiningPage : public QWidget
{
    Q_OBJECT
public:
    explicit MiningPage(const PlatformStyle* platform_style, QWidget* parent = nullptr);
    void setClientModel(ClientModel* client_model);
    void setWalletModel(WalletModel* wallet_model);

private Q_SLOTS:
    void onStartStop();
    void onNewAddress();
    void onModeChanged();
    void refresh();
    void onLogLine(const QString& line);
    void onError(const QString& text);
    void onSettingEdited();

private:
    void loadFromController();
    bool ensureAddress();
    static QString formatHashrate(double hps);
    static QString formatDuration(double seconds);

    const PlatformStyle* m_platformStyle;
    ClientModel* m_clientModel{nullptr};
    WalletModel* m_walletModel{nullptr};
    MiningController* m_controller{nullptr};
    bool m_loading{false};

    QRadioButton* m_soloRadio;
    QRadioButton* m_poolRadio;
    QSpinBox* m_threadsSpin;
    QLabel* m_threadsHint;
    QLineEdit* m_addressEdit;
    QPushButton* m_newAddressButton;
    QWidget* m_poolBox;
    QLineEdit* m_poolUrlEdit;
    QLineEdit* m_poolUserEdit;
    QLineEdit* m_poolPassEdit;
    QCheckBox* m_idleCheck;
    QSpinBox* m_idleMinutesSpin;
    QCheckBox* m_autostartCheck;
    QPushButton* m_startButton;
    QLabel* m_stateValue;
    QLabel* m_hashrateValue;
    QLabel* m_engineValue;
    QLabel* m_networkValue;
    QLabel* m_estimateLabel;
    QLabel* m_estimateValue;
    QLabel* m_resultLabel;
    QLabel* m_resultValue;
    QPlainTextEdit* m_logView;
};

#endif // GLOBALBOOST_QT_MININGPAGE_H

#include <cmath>

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QProcess>
#include <QRunnable>
#include <QStandardPaths>
#include <QThreadPool>

#include "adbprocess.h"
#include "controlmsg.h"
#include "controller.h"
#include "touchscript.h"

namespace {
const int kScriptVersion = 1;

QString defaultScriptDir()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (base.isEmpty()) {
        base = QDir::homePath();
    }
    return base + "/QtScrcpy/touch";
}

// 调试日志：qInfo 只有带控制台才有输出，GUI 启动时写文件才能看到
QString debugLogPath()
{
    return defaultScriptDir() + "/replay-debug.log";
}

void debugLog(const QString &line)
{
    qInfo().noquote() << line;
    // GUI 线程和截图存盘线程都会写，加锁防交错
    static QMutex logMutex;
    QMutexLocker lock(&logMutex);
    QDir().mkpath(defaultScriptDir());
    QFile f(debugLogPath());
    if (f.open(QIODevice::Append | QIODevice::Text)) {
        f.write(QDateTime::currentDateTime().toString("HH:mm:ss.zzz").toUtf8()
                + " " + line.toUtf8() + "\n");
        f.close();
    }
}

const char *actionName(int action)
{
    switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
        return "DOWN";
    case AMOTION_EVENT_ACTION_UP:
        return "UP";
    case AMOTION_EVENT_ACTION_MOVE:
        return "MOVE";
    default:
        return "?";
    }
}

// PNG 存盘任务：丢线程池，避免阻塞回放定时器
class SaveShotTask : public QRunnable
{
public:
    SaveShotTask(const QImage &img, const QString &path)
        : m_img(img)
        , m_path(path)
    {
    }

    void run() override
    {
        if (m_img.save(m_path, "PNG")) {
            debugLog(QString("shot saved: %1 (%2x%3)")
                         .arg(m_path)
                         .arg(m_img.width())
                         .arg(m_img.height()));
        } else {
            debugLog(QString("shot FAILED: cannot write %1").arg(m_path));
        }
    }

private:
    QImage m_img;
    QString m_path;
};
} // namespace

TouchScript::TouchScript(Controller *controller, QObject *parent)
    : QObject(parent)
    , m_controller(controller)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &TouchScript::onTick);
}

TouchScript::~TouchScript()
{
    // 析构时不补发 UP：此时 Controller 正在销毁，向其投递事件不安全
    m_timer.stop();
    m_replaying = false;
    m_shotQueue.clear();
    if (m_shotProc) {
        m_shotProc->kill();
    }
    // 等待在途的 PNG 存盘任务，避免进程退出时线程还在写文件
    QThreadPool::globalInstance()->waitForDone(3000);
}

void TouchScript::setSerial(const QString &serial)
{
    m_serial = serial;
}

void TouchScript::setFrameShotter(std::function<QImage()> shotter)
{
    m_frameShot = std::move(shotter);
}

bool TouchScript::isRecording() const
{
    return m_recording;
}

bool TouchScript::isReplaying() const
{
    return m_replaying;
}

void TouchScript::startRecord(const QSize &frameSize)
{
    if (m_replaying) {
        stopReplay();
    }
    m_events.clear();
    m_frameSize = frameSize;
    m_recordClock.start();
    m_recording = true;
    emit stateChanged(true, false);
}

QString TouchScript::stopRecord()
{
    if (!m_recording) {
        return QString();
    }
    m_recording = false;

    QString path;
    if (!m_events.isEmpty()) {
        path = save();
    } else {
        qWarning() << "touch script: no events recorded";
    }
    emit stateChanged(false, m_replaying);
    return path;
}

void TouchScript::onUserTouch(int action, int actionButtons, int buttons, const QPoint &pos)
{
    if (!m_recording) {
        return;
    }
    Event e;
    e.t = static_cast<int>(m_recordClock.elapsed());
    e.action = action;
    e.actionButtons = actionButtons;
    e.buttons = buttons;
    e.x = pos.x();
    e.y = pos.y();
    m_events.append(e);
}

bool TouchScript::replay(const QString &path, const qsc::TouchReplayOptions &options)
{
    if (m_recording) {
        qWarning() << "touch script: cannot replay while recording";
        return false;
    }
    stopReplay();

    if (!load(path)) {
        return false;
    }

    m_options = options;
    if (m_options.delayFactorMin > m_options.delayFactorMax) {
        qSwap(m_options.delayFactorMin, m_options.delayFactorMax);
    }
    if (m_options.seed != 0) {
        m_rng.seed(m_options.seed);
    } else {
        // QRandomGenerator::seed() 默认用固定种子，这里用全局生成器取真随机种子
        m_rng.seed(QRandomGenerator::global()->generate());
    }

    // 每次回放清空旧日志，让 replay-debug.log 只对应最近一次运行
    {
        QDir().mkpath(defaultScriptDir());
        QFile f(debugLogPath());
        if (f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            f.close();
        }
    }

    // 每次点击（DOWN→UP）后自动补 N 次快速点击，固定间隔不随机；
    // 后续原始事件整体后移补点占用的时间，保持原脚本节奏
    if (m_options.repeatClicks > 0 && m_options.repeatIntervalMs > 0) {
        QVector<Event> expanded;
        expanded.reserve(m_playEvents.size() * 2);
        int shift = 0;
        int bursts = 0;
        for (int i = 0; i < m_playEvents.size(); ++i) {
            Event e = m_playEvents[i];
            e.t += shift;
            expanded.append(e);
            const bool isTap = AMOTION_EVENT_ACTION_DOWN == m_playEvents[i].action
                && i + 1 < m_playEvents.size()
                && AMOTION_EVENT_ACTION_UP == m_playEvents[i + 1].action;
            if (!isTap) {
                continue;
            }
            Event up = m_playEvents[i + 1];
            up.t += shift;
            expanded.append(up);
            ++i;
            ++bursts;
            // 补点：从原 UP 起每 interval 一次 DOWN，短按 30ms 后 UP，互不重叠
            int t = up.t;
            for (int k = 0; k < m_options.repeatClicks; ++k) {
                t += m_options.repeatIntervalMs;
                Event d = e;
                d.t = t;
                d.synth = true;
                expanded.append(d);
                t += 30;
                Event u = up;
                u.t = t;
                u.synth = true;
                expanded.append(u);
            }
            shift = t - up.t;
        }
        if (bursts > 0) {
            debugLog(QString("repeat clicks: +%1 x %2ms after each of %3 taps -> %4 events")
                         .arg(m_options.repeatClicks)
                         .arg(m_options.repeatIntervalMs)
                         .arg(bursts)
                         .arg(expanded.size()));
            m_playEvents = expanded;
        }
    }

    debugLog(QString("=== replay start: %1 | events=%2 frame=%3x%4 sigma=%5 factor=[%6,%7] extraMax=%8 seed=%9")
                 .arg(path)
                 .arg(m_playEvents.size())
                 .arg(m_playFrameSize.width())
                 .arg(m_playFrameSize.height())
                 .arg(m_options.sigmaPx)
                 .arg(m_options.delayFactorMin)
                 .arg(m_options.delayFactorMax)
                 .arg(m_options.extraDelayMaxMs)
                 .arg(m_options.seed));

    m_shotQueue.clear();
    if (m_options.screenshots) {
        m_shotDir = defaultScriptDir() + "/shots/"
            + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss");
        QDir().mkpath(m_shotDir);
        debugLog(QString("screenshots on -> %1").arg(m_shotDir));
        queueShot("00_baseline");
    } else {
        m_shotDir.clear();
    }

    // 为每个手势（DOWN 起）预先生成一个整体平移偏移，保证手势形状不变
    m_offsets.resize(m_playEvents.size());
    QPointF cur(0.0, 0.0);
    bool hasCur = false;
    for (int i = 0; i < m_playEvents.size(); ++i) {
        if (AMOTION_EVENT_ACTION_DOWN == m_playEvents[i].action) {
            // 补点（synth）复用父手势的偏移，保证补点落在同一位置
            if (!m_playEvents[i].synth) {
                cur = randomOffset();
            }
            hasCur = true;
        }
        m_offsets[i] = hasCur ? cur : QPointF(0.0, 0.0);
    }
    for (int i = 0; i < m_playEvents.size(); ++i) {
        if (AMOTION_EVENT_ACTION_DOWN == m_playEvents[i].action) {
            debugLog(QString("gesture #%1 at t=%2ms offset=(%3,%4)")
                         .arg(i)
                         .arg(m_playEvents[i].t)
                         .arg(m_offsets[i].x(), 0, 'f', 1)
                         .arg(m_offsets[i].y(), 0, 'f', 1));
        }
    }

    m_playIndex = 0;
    m_pointerDown = false;
    m_replaying = true;
    m_playPath = path;
    emit stateChanged(m_recording, true);

    // 起步延迟：给界面一点反应时间
    scheduleNext(static_cast<int>(m_rng.bounded(100, 301)));
    return true;
}

void TouchScript::stopReplay()
{
    m_timer.stop();
    if (!m_replaying) {
        return;
    }
    // 中途停止时补发 UP，避免设备端残留按下状态
    if (m_pointerDown && m_controller) {
        ControlMsg *msg = new ControlMsg(ControlMsg::CMT_INJECT_TOUCH);
        msg->setInjectTouchMsgData(
            static_cast<quint64>(POINTER_ID_GENERIC_FINGER),
            AMOTION_EVENT_ACTION_UP,
            static_cast<AndroidMotioneventButtons>(0),
            static_cast<AndroidMotioneventButtons>(0),
            QRect(m_lastPlayPos, m_playFrameSize),
            0.0f);
        m_controller->postControlMsg(msg);
        m_pointerDown = false;
    }
    debugLog(QString("=== replay stopped by user/state at #%1 (of %2)")
                 .arg(m_playIndex)
                 .arg(m_playEvents.size()));
    m_replaying = false;
    emit stateChanged(m_recording, false);
}

QString TouchScript::save() const
{
    const QString dirPath = defaultScriptDir();
    if (!QDir().mkpath(dirPath)) {
        qWarning() << "touch script: cannot create dir" << dirPath;
        return QString();
    }
    const QString path = dirPath + "/"
        + QDateTime::currentDateTime().toString("yyyyMMdd_HHmmss") + ".json";

    QJsonObject root;
    root["version"] = kScriptVersion;
    root["frameW"] = m_frameSize.width();
    root["frameH"] = m_frameSize.height();

    QJsonArray arr;
    for (const Event &e : m_events) {
        QJsonObject o;
        o["t"] = e.t;
        o["a"] = e.action;
        o["ab"] = e.actionButtons;
        o["b"] = e.buttons;
        o["x"] = e.x;
        o["y"] = e.y;
        arr.append(o);
    }
    root["events"] = arr;

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "touch script: cannot open" << path << f.errorString();
        return QString();
    }
    f.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    f.close();

    qInfo() << "touch script saved:" << path << "events:" << m_events.size();
    return path;
}

bool TouchScript::load(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning() << "touch script: cannot open" << path << f.errorString();
        return false;
    }
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        qWarning() << "touch script: invalid json" << path << err.errorString();
        return false;
    }
    const QJsonObject root = doc.object();
    m_playFrameSize = QSize(root["frameW"].toInt(), root["frameH"].toInt());
    if (!m_playFrameSize.isValid() || m_playFrameSize.isEmpty()) {
        qWarning() << "touch script: invalid frame size in" << path;
        return false;
    }

    m_playEvents.clear();
    const QJsonArray arr = root["events"].toArray();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        Event e;
        e.t = o["t"].toInt();
        e.action = o["a"].toInt();
        e.actionButtons = o["ab"].toInt();
        e.buttons = o["b"].toInt();
        e.x = o["x"].toInt();
        e.y = o["y"].toInt();
        m_playEvents.append(e);
    }
    if (m_playEvents.isEmpty()) {
        qWarning() << "touch script: empty script" << path;
        return false;
    }
    debugLog(QString("loaded %1 events from %2 (frame %3x%4)")
                 .arg(m_playEvents.size())
                 .arg(path)
                 .arg(m_playFrameSize.width())
                 .arg(m_playFrameSize.height()));
    return true;
}

QPointF TouchScript::randomOffset()
{
    if (m_options.sigmaPx <= 0.0) {
        return QPointF(0.0, 0.0);
    }
    // Box-Muller 变换生成二维高斯偏移（该 Qt 版本的 QRandomGenerator
    // 没有 generateGaussianDistribution / bounded(double, double)）
    const double twoPi = 6.28318530717958647692;
    double u1 = m_rng.generateDouble();
    while (u1 <= 1e-12) {
        u1 = m_rng.generateDouble();
    }
    const double u2 = m_rng.generateDouble();
    const double radius = std::sqrt(-2.0 * std::log(u1));
    const double theta = twoPi * u2;
    return QPointF(radius * std::cos(theta) * m_options.sigmaPx,
                   radius * std::sin(theta) * m_options.sigmaPx);
}

int TouchScript::randomizedDelay(int baseDelayMs)
{
    double factor = 1.0;
    if (m_options.delayFactorMax > m_options.delayFactorMin && m_options.delayFactorMax > 0.0) {
        factor = m_options.delayFactorMin
            + m_rng.generateDouble() * (m_options.delayFactorMax - m_options.delayFactorMin);
    } else if (m_options.delayFactorMin > 0.0) {
        factor = m_options.delayFactorMin;
    }
    int extra = 0;
    if (m_options.extraDelayMaxMs > 0) {
        extra = static_cast<int>(m_rng.generateDouble() * (m_options.extraDelayMaxMs + 1));
    }
    int delay = static_cast<int>(baseDelayMs * factor) + extra;
    return qMax(delay, 1);
}

void TouchScript::scheduleNext(int delayMs)
{
    m_timer.start(qMax(delayMs, 0));
}

void TouchScript::onTick()
{
    if (!m_replaying) {
        return;
    }
    if (m_playIndex >= m_playEvents.size()) {
        finishReplay(true, QString("replay finished: %1").arg(m_playPath));
        return;
    }

    const int idx = m_playIndex++;
    injectAt(idx);

    if (m_playIndex < m_playEvents.size()) {
        const int delta = m_playEvents[m_playIndex].t - m_playEvents[idx].t;
        // 补点（synth）的间隔固定，不参与随机化
        const bool synthNext = m_playEvents[m_playIndex].synth;
        const int delay = synthNext ? delta : randomizedDelay(delta);
        debugLog(QString("  next: #%1 at t=%2ms, script delta=%3ms -> delay=%4%5")
                     .arg(m_playIndex)
                     .arg(m_playEvents[m_playIndex].t)
                     .arg(delta)
                     .arg(delay)
                     .arg(synthNext ? " (synth fixed)" : QString()));
        scheduleNext(delay);
    } else {
        // 最后一个事件注入完后留一点时间收尾
        const int delay = randomizedDelay(100);
        debugLog(QString("  last event injected, finish in %1ms").arg(delay));
        scheduleNext(delay);
    }
}

void TouchScript::injectAt(int index)
{
    const Event &e = m_playEvents[index];
    QPoint pos(qRound(e.x + m_offsets[index].x()), qRound(e.y + m_offsets[index].y()));
    pos.setX(qBound(0, pos.x(), m_playFrameSize.width() - 1));
    pos.setY(qBound(0, pos.y(), m_playFrameSize.height() - 1));

    ControlMsg *msg = new ControlMsg(ControlMsg::CMT_INJECT_TOUCH);
    msg->setInjectTouchMsgData(
        static_cast<quint64>(POINTER_ID_GENERIC_FINGER),
        static_cast<AndroidMotioneventAction>(e.action),
        static_cast<AndroidMotioneventButtons>(e.actionButtons),
        static_cast<AndroidMotioneventButtons>(e.buttons),
        QRect(pos, m_playFrameSize),
        AMOTION_EVENT_ACTION_DOWN == e.action ? 1.0f : 0.0f);
    if (m_controller) {
        m_controller->postControlMsg(msg);
        debugLog(QString("inject #%1 %2 script_t=%3ms raw=(%4,%5) off=(%6,%7) -> (%8,%9)")
                     .arg(index)
                     .arg(actionName(e.action))
                     .arg(e.t)
                     .arg(e.x)
                     .arg(e.y)
                     .arg(m_offsets[index].x(), 0, 'f', 1)
                     .arg(m_offsets[index].y(), 0, 'f', 1)
                     .arg(pos.x())
                     .arg(pos.y()));
        if (m_options.screenshots && !e.synth) {
            const QString fileBase = QString("%1_%2_t%3")
                                         .arg(index, 2, 10, QChar('0'))
                                         .arg(QString::fromLatin1(actionName(e.action)))
                                         .arg(e.t);
            queueShot(fileBase);
            // 300ms 后补拍一张：注入瞬间的帧受视频延迟影响，显示的其实是上一击的效果；
            // 延迟帧才能直接拍到本击生效后的画面
            QTimer::singleShot(300, this, [this, fileBase]() {
                if (m_replaying || !m_shotDir.isEmpty()) {
                    queueShot(fileBase + "_late");
                }
            });
        }
    } else {
        delete msg;
        debugLog(QString("inject #%1 FAILED: controller is null").arg(index));
    }

    m_lastPlayPos = pos;
    m_pointerDown = (AMOTION_EVENT_ACTION_UP != e.action);
}

void TouchScript::finishReplay(bool success, const QString &message)
{
    m_timer.stop();
    m_replaying = false;
    m_pointerDown = false;
    emit stateChanged(m_recording, false);
    emit replayFinished(success, message);
    debugLog(QString("=== replay %1: %2")
                 .arg(success ? "finished" : "failed")
                 .arg(message));
    if (success) {
        qInfo() << message;
    }
}

void TouchScript::queueShot(const QString &fileBase)
{
    if (m_shotDir.isEmpty()) {
        return;
    }
    const QString path = m_shotDir + "/" + fileBase + ".png";

    // 优先截解码帧：同步拷贝约 10ms，存盘走后台线程，不拖慢回放时序
    if (m_frameShot) {
        const QImage img = m_frameShot();
        if (!img.isNull()) {
            debugLog(QString("frame shot: %1").arg(fileBase));
            saveFrameAsync(img, path);
            return;
        }
        debugLog(QString("frame shot unavailable (%1), fallback to adb").arg(fileBase));
    }

    m_shotQueue.append(path);
    debugLog(QString("shot queued: %1.png").arg(fileBase));
    startNextShot();
}

void TouchScript::saveFrameAsync(const QImage &img, const QString &path)
{
    QThreadPool::globalInstance()->start(new SaveShotTask(img, path));
}

void TouchScript::startNextShot()
{
    if (m_shotProc || m_shotQueue.isEmpty()) {
        return;
    }
    const QString adb = qsc::AdbProcess::adbPath();
    if (adb.isEmpty()) {
        debugLog("shot FAILED: adb not found, screenshots disabled");
        m_shotQueue.clear();
        return;
    }

    const QString path = m_shotQueue.takeFirst();
    m_shotProc = new QProcess(this);
    m_shotProc->setProgram(adb);
    QStringList args;
    if (!m_serial.isEmpty()) {
        args << "-s" << m_serial;
    }
    args << "exec-out" << "screencap" << "-p";
    m_shotProc->setArguments(args);

    connect(m_shotProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
            this, [this, path](int exitCode, QProcess::ExitStatus status) {
                if (!m_shotProc) {
                    return;
                }
                const QByteArray png = m_shotProc->readAllStandardOutput();
                const bool valid = status == QProcess::NormalExit && exitCode == 0
                    && png.size() > 8
                    && static_cast<unsigned char>(png.at(0)) == 0x89;
                if (valid) {
                    QFile f(path);
                    if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                        f.write(png);
                        f.close();
                        debugLog(QString("shot saved: %1 (%2 bytes)").arg(path).arg(png.size()));
                    } else {
                        debugLog(QString("shot FAILED: cannot write %1").arg(path));
                    }
                } else {
                    const QString err = QString::fromUtf8(m_shotProc->readAllStandardError()).trimmed();
                    debugLog(QString("shot FAILED: %1 exit=%2 %3").arg(path).arg(exitCode).arg(err));
                }
                m_shotProc->deleteLater();
                m_shotProc = nullptr;
                startNextShot();
            });
    connect(m_shotProc, &QProcess::errorOccurred, this, [this, path](QProcess::ProcessError err) {
        if (err != QProcess::FailedToStart) {
            return; // crash 等会跟着 finished 走，这里只处理启动失败
        }
        debugLog(QString("shot FAILED: adb cannot start (%1)").arg(path));
        m_shotProc->deleteLater();
        m_shotProc = nullptr;
        m_shotQueue.clear();
    });
    m_shotProc->start();
}

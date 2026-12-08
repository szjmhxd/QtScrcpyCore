#include <cmath>

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>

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

    // 为每个手势（DOWN 起）预先生成一个整体平移偏移，保证手势形状不变
    m_offsets.resize(m_playEvents.size());
    QPointF cur(0.0, 0.0);
    bool hasCur = false;
    for (int i = 0; i < m_playEvents.size(); ++i) {
        if (AMOTION_EVENT_ACTION_DOWN == m_playEvents[i].action) {
            cur = randomOffset();
            hasCur = true;
        }
        m_offsets[i] = hasCur ? cur : QPointF(0.0, 0.0);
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
        scheduleNext(randomizedDelay(delta));
    } else {
        // 最后一个事件注入完后留一点时间收尾
        scheduleNext(randomizedDelay(100));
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
    } else {
        delete msg;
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
    if (success) {
        qInfo() << message;
    }
}

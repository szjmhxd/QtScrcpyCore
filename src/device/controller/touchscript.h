#ifndef TOUCHSCRIPT_H
#define TOUCHSCRIPT_H

#include <QElapsedTimer>
#include <QImage>
#include <QPointF>
#include <QRandomGenerator>
#include <QSize>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <functional>

#include "QtScrcpyCoreDef.h"

class Controller;
class QProcess;

// 录制用户触控事件（帧坐标 + 相对时间戳），并支持带随机化的回放：
//  - 位置抖动：每个手势（DOWN 到 UP）整体平移同一个高斯偏移，保持手势形状不变
//  - 延时随机：事件间隔乘以随机倍率，并叠加随机额外延迟
// 录制与回放均在 GUI 线程完成，回放通过 QTimer 逐条注入 ControlMsg。
class TouchScript : public QObject
{
    Q_OBJECT
public:
    explicit TouchScript(Controller *controller, QObject *parent = nullptr);
    virtual ~TouchScript();

    bool isRecording() const;
    bool isReplaying() const;

    // 录制接口
    void startRecord(const QSize &frameSize);
    // 停止并保存，返回脚本路径；没有事件时返回空串
    QString stopRecord();

    // InputConvertNormal 在每个真实触控事件上调用（帧坐标）
    void onUserTouch(int action, int actionButtons, int buttons, const QPoint &pos);

    // 回放接口：path 为 stopRecord 保存的 json 文件
    bool replay(const QString &path, const qsc::TouchReplayOptions &options);
    void stopReplay();

    // 回放截图用的设备序列号（adb -s），空表示单设备
    void setSerial(const QString &serial);

    // 截当前解码帧（Device 提供）。返回空图表示不可用，回退到 adb 截图
    void setFrameShotter(std::function<QImage()> shotter);

signals:
    void stateChanged(bool recording, bool replaying);
    void replayFinished(bool success, const QString &message);

private:
    struct Event {
        int t = 0;            // 相对录制开始的毫秒
        int action = 0;       // AndroidMotioneventAction
        int actionButtons = 0;// AndroidMotioneventButtons
        int buttons = 0;      // AndroidMotioneventButtons
        int x = 0;
        int y = 0;
        bool synth = false;   // 回放时自动补的快速点击（延迟固定，不参与随机化；不写入脚本文件）
    };

    QString save() const;
    bool load(const QString &path);
    QPointF randomOffset();
    int randomizedDelay(int baseDelayMs);
    void scheduleNext(int delayMs);
    void onTick();
    void injectAt(int index);
    void finishReplay(bool success, const QString &message);

    // adb 截图：串行队列，异步执行，不阻塞回放定时器
    void queueShot(const QString &fileBase);
    void startNextShot();
    // 帧截图存盘：丢给独立线程，PNG 压缩不堵回放
    void saveFrameAsync(const QImage &img, const QString &path);

    Controller *m_controller = nullptr;

    // record state
    bool m_recording = false;
    QSize m_frameSize;
    QElapsedTimer m_recordClock;
    QVector<Event> m_events;

    // replay state
    bool m_replaying = false;
    QVector<Event> m_playEvents;
    QVector<QPointF> m_offsets; // 每个事件所属手势的平移偏移
    QSize m_playFrameSize;
    int m_playIndex = 0;
    bool m_pointerDown = false; // 回放中途停止时用于补发 UP
    QPoint m_lastPlayPos;
    qsc::TouchReplayOptions m_options;
    QRandomGenerator m_rng;
    QTimer m_timer;
    QString m_playPath;

    // screenshot state
    QString m_serial;
    QString m_shotDir;
    QStringList m_shotQueue;
    QProcess *m_shotProc = nullptr;
    std::function<QImage()> m_frameShot;
};

#endif // TOUCHSCRIPT_H

#pragma once

#include <QDebug>
#include <QElapsedTimer>
#include <QLoggingCategory>

namespace mixxx::rekordbox {

inline const QLoggingCategory& timingCategory() {
    static const QLoggingCategory category("mixxx.rekordbox.timing", QtWarningMsg);
    return category;
}

class ScopedTiming {
  public:
    explicit ScopedTiming(const char* stage)
            : m_stage(stage), m_enabled(timingCategory().isInfoEnabled()) {
        if (m_enabled) {
            m_timer.start();
        }
    }
    ~ScopedTiming() {
        if (m_enabled) {
            qCInfo(timingCategory) << m_stage << m_timer.nsecsElapsed() / 1000000.0 << "ms";
        }
    }
    ScopedTiming(const ScopedTiming&) = delete;
    ScopedTiming& operator=(const ScopedTiming&) = delete;

  private:
    const char* m_stage;
    bool m_enabled;
    QElapsedTimer m_timer;
};

}

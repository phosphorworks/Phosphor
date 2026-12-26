// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <session/IdleHolds.h>

#include <QFile>
#include <QFileInfo>

#include <algorithm>

namespace Phosphor {

QString processName(qint64 pid)
{
    if (pid <= 0) {
        return {};
    }
    // The kernel adds this when an update replaced the program.
    static constexpr QLatin1StringView replaced(" (deleted)");
    QString program = QFile::symLinkTarget(QStringLiteral("/proc/%1/exe").arg(pid));
    if (program.endsWith(replaced)) {
        program.chop(replaced.size());
    }
    return QFileInfo(program).fileName();
}

IdleHolds::IdleHolds(QObject* parent)
    : QObject(parent)
{
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &IdleHolds::onHoldEnds);
}

std::expected<QString, QString> IdleHolds::add(const Request& request)
{
    if (m_holds.size() >= MaxHolds) {
        return std::unexpected(QStringLiteral("There are %1 holds already").arg(MaxHolds));
    }
    const QString id = QStringLiteral("hold-%1").arg(m_nextId++);
    m_holds.push_back({.id = id,
                       .app = request.app.left(MaxTextLength),
                       .reason = request.reason.left(MaxTextLength),
                       .end = request.duration > std::chrono::milliseconds::zero()
                           ? QDeadlineTimer(request.duration)
                           : QDeadlineTimer(QDeadlineTimer::Forever),
                       .connection = request.connection});
    startTimer();
    Q_EMIT changed();
    return id;
}

bool IdleHolds::release(const QString& id)
{
    return removeIf([&id](const Hold& hold) {
        return hold.id == id;
    });
}

void IdleHolds::releaseConnection(quint64 connection)
{
    if (connection != 0) {
        removeIf([connection](const Hold& hold) {
            return hold.connection == connection;
        });
    }
}

void IdleHolds::clear()
{
    removeIf([](const Hold&) {
        return true;
    });
}

std::vector<IdleInhibitor> IdleHolds::list() const
{
    std::vector<IdleInhibitor> inhibitors;
    inhibitors.reserve(m_holds.size());
    for (const Hold& hold : m_holds) {
        inhibitors.push_back(
            {.id = hold.id, .app = hold.app, .kind = QStringLiteral("command"), .reason = hold.reason});
    }
    return inhibitors;
}

void IdleHolds::onHoldEnds()
{
    removeIf([](const Hold& hold) {
        return hold.end.hasExpired();
    });
    // The timer can come a moment before the end.
    startTimer();
}

void IdleHolds::startTimer()
{
    const auto next = std::ranges::min_element(m_holds, {}, &Hold::end);
    if (next == m_holds.end() || next->end.isForever()) {
        m_timer.stop();
        return;
    }
    m_timer.start(std::chrono::ceil<std::chrono::milliseconds>(next->end.remainingTimeAsDuration()));
}

template<typename Predicate>
bool IdleHolds::removeIf(Predicate ends)
{
    if (std::erase_if(m_holds, ends) == 0) {
        return false;
    }
    startTimer();
    Q_EMIT changed();
    return true;
}

} // namespace Phosphor

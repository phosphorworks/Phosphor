// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QDeadlineTimer>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <cstddef>
#include <expected>
#include <vector>

namespace Phosphor {

/// Something that stops the idle time of the session.
struct IdleInhibitor
{
    QString id;
    QString app;
    QString kind; ///< command, dbus or wayland
    QString reason;
};

/// The name of the program of @p pid. Empty when the process is gone.
[[nodiscard]] QString processName(qint64 pid);

/**
 * @brief The holds of session.inhibitIdle.
 *
 * A hold ends with its release, after its time, or with the connection that made it.
 */
class IdleHolds final : public QObject
{
    Q_OBJECT

public:
    static constexpr std::size_t MaxHolds = 256;
    static constexpr qsizetype MaxTextLength = 256;

    struct Request
    {
        QString app;
        QString reason;
        std::chrono::milliseconds duration{0}; ///< 0: until the release.
        quint64 connection = 0; ///< The hold ends when this connection closes. 0: it does not depend on one.
    };

    explicit IdleHolds(QObject* parent = nullptr);

    /// Gives the ID of the new hold, or the reason why there is none.
    [[nodiscard]] std::expected<QString, QString> add(const Request& request);
    /// False when there is no such hold.
    bool release(const QString& id);
    void releaseConnection(quint64 connection);
    void clear();

    [[nodiscard]] std::size_t size() const noexcept
    {
        return m_holds.size();
    }
    /// The holds, the oldest first.
    [[nodiscard]] std::vector<IdleInhibitor> list() const;

Q_SIGNALS:
    void changed();

private:
    struct Hold
    {
        QString id;
        QString app;
        QString reason;
        QDeadlineTimer end;
        quint64 connection = 0;
    };

    void onHoldEnds();
    void startTimer();
    template<typename Predicate>
    bool removeIf(Predicate ends);

    std::vector<Hold> m_holds;
    QTimer m_timer; ///< Runs until the next hold ends.
    quint64 m_nextId = 1;
};

} // namespace Phosphor

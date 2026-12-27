// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QObject>
#include <QVariantMap>

#include <functional>

namespace Phosphor {

/**
 * @brief An IPC event that tells the new state of something.
 *
 * Several changes in one turn of the event loop give one event. A change that ends at the state that the last event
 * told gives none. It is a member of its target.
 */
class StateEvent
{
public:
    using Read = std::function<QVariantMap()>;
    using Send = std::function<void(const QVariantMap& before, const QVariantMap& now)>;

    /// @p read gives the values that count as a change. It runs one time here, for the state that no event tells.
    StateEvent(QObject* target, Read read, Send send);

    StateEvent(const StateEvent&) = delete;
    StateEvent& operator=(const StateEvent&) = delete;

    /// Something could have changed.
    void check();

private:
    void sendIfChanged();

    QObject* m_target = nullptr;
    Read m_read;
    Send m_send;
    QVariantMap m_last;
    bool m_queued = false;
};

} // namespace Phosphor

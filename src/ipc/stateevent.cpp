// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <ipc/StateEvent.h>

#include <utility>

namespace Phosphor {

StateEvent::StateEvent(QObject* target, Read read, Send send)
    : m_target(target)
    , m_read(std::move(read))
    , m_send(std::move(send))
    , m_last(m_read())
{
}

void StateEvent::check()
{
    if (std::exchange(m_queued, true)) {
        return;
    }
    // The queued call does not come after the end of the target.
    QMetaObject::invokeMethod(
        m_target,
        [this]() {
            m_queued = false;
            sendIfChanged();
        },
        Qt::QueuedConnection);
}

void StateEvent::sendIfChanged()
{
    const QVariantMap now = m_read();
    if (now == m_last) {
        return;
    }
    const QVariantMap before = std::exchange(m_last, now);
    m_send(before, now);
}

} // namespace Phosphor

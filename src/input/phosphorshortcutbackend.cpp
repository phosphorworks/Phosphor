// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <input/PhosphorShortcutBackend.h>

#include <core/Compositor.h>

#include <QKeyCombination>

#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

namespace Phosphor {

namespace {

[[nodiscard]] std::uint32_t qtKeyToXkbKeysym(Qt::Key key) noexcept
{
    if (key >= Qt::Key_A && key <= Qt::Key_Z) {
        return static_cast<std::uint32_t>(XKB_KEY_a + (key - Qt::Key_A));
    }
    if (key >= Qt::Key_0 && key <= Qt::Key_9) {
        return static_cast<std::uint32_t>(XKB_KEY_0 + (key - Qt::Key_0));
    }
    if (key >= Qt::Key_F1 && key <= Qt::Key_F24) {
        return static_cast<std::uint32_t>(XKB_KEY_F1 + (key - Qt::Key_F1));
    }
    switch (key) {
    case Qt::Key_Escape:
        return XKB_KEY_Escape;
    case Qt::Key_Tab:
        return XKB_KEY_Tab;
    case Qt::Key_Backtab:
        return XKB_KEY_ISO_Left_Tab;
    case Qt::Key_Backspace:
        return XKB_KEY_BackSpace;
    case Qt::Key_Return:
        return XKB_KEY_Return;
    case Qt::Key_Enter:
        return XKB_KEY_KP_Enter;
    case Qt::Key_Insert:
        return XKB_KEY_Insert;
    case Qt::Key_Delete:
        return XKB_KEY_Delete;
    case Qt::Key_Pause:
        return XKB_KEY_Pause;
    case Qt::Key_Print:
        return XKB_KEY_Print;
    case Qt::Key_Home:
        return XKB_KEY_Home;
    case Qt::Key_End:
        return XKB_KEY_End;
    case Qt::Key_Left:
        return XKB_KEY_Left;
    case Qt::Key_Up:
        return XKB_KEY_Up;
    case Qt::Key_Right:
        return XKB_KEY_Right;
    case Qt::Key_Down:
        return XKB_KEY_Down;
    case Qt::Key_PageUp:
        return XKB_KEY_Page_Up;
    case Qt::Key_PageDown:
        return XKB_KEY_Page_Down;
    case Qt::Key_Space:
        return XKB_KEY_space;
    case Qt::Key_Minus:
        return XKB_KEY_minus;
    case Qt::Key_Equal:
        return XKB_KEY_equal;
    case Qt::Key_Plus:
        return XKB_KEY_plus;
    case Qt::Key_BracketLeft:
        return XKB_KEY_bracketleft;
    case Qt::Key_BracketRight:
        return XKB_KEY_bracketright;
    case Qt::Key_Backslash:
        return XKB_KEY_backslash;
    case Qt::Key_Semicolon:
        return XKB_KEY_semicolon;
    case Qt::Key_Apostrophe:
        return XKB_KEY_apostrophe;
    case Qt::Key_QuoteLeft:
        return XKB_KEY_grave;
    case Qt::Key_Comma:
        return XKB_KEY_comma;
    case Qt::Key_Period:
        return XKB_KEY_period;
    case Qt::Key_Slash:
        return XKB_KEY_slash;
    default:
        if (key >= 0x20 && key <= 0x7E) {
            return static_cast<std::uint32_t>(xkb_keysym_to_lower(static_cast<xkb_keysym_t>(key)));
        }
        return 0;
    }
}

} // namespace

PhosphorShortcutBackend::PhosphorShortcutBackend(Compositor* compositor, QSet<QString> unhandledIds, QObject* parent)
    : PhosphorShortcuts::IBackend(parent)
    , m_compositor(compositor)
    , m_unhandledIds(std::move(unhandledIds))
{
    if (m_compositor) {
        m_compositor->input().setShortcutCallback(&PhosphorShortcutBackend::onShortcutTriggered, this);
    }
}

PhosphorShortcutBackend::~PhosphorShortcutBackend()
{
    detach();
}

void PhosphorShortcutBackend::detach()
{
    if (m_compositor) {
        for (auto it = m_records.begin(); it != m_records.end(); ++it) {
            const QByteArray utf8 = it.key().toUtf8();
            m_compositor->input().unregisterShortcutBind(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
            it->bound = false;
        }
        m_compositor->input().setShortcutCallback(nullptr, nullptr);
        m_compositor = nullptr;
    }
}

bool PhosphorShortcutBackend::keySequenceToXkb(const QKeySequence& seq, std::uint32_t& outMods,
                                               std::uint32_t& outKeysym) noexcept
{
    outMods = ModNone;
    outKeysym = 0;
    if (seq.count() != 1) {
        return false;
    }
    const QKeyCombination combo = seq[0];
    const Qt::KeyboardModifiers qtMods = combo.keyboardModifiers();
    if (qtMods.testFlag(Qt::ShiftModifier)) {
        outMods |= ModShift;
    }
    if (qtMods.testFlag(Qt::ControlModifier)) {
        outMods |= ModCtrl;
    }
    if (qtMods.testFlag(Qt::AltModifier)) {
        outMods |= ModAlt;
    }
    if (qtMods.testFlag(Qt::MetaModifier)) {
        outMods |= ModSuper;
    }
    outKeysym = qtKeyToXkbKeysym(combo.key());
    return outKeysym != 0;
}

bool PhosphorShortcutBackend::syncBindToInput(const QString& id, const QKeySequence& seq)
{
    if (!m_compositor || m_unhandledIds.contains(id)) {
        return false;
    }
    const QByteArray utf8 = id.toUtf8();
    const std::string idStr(utf8.constData(), static_cast<std::size_t>(utf8.size()));
    std::uint32_t mods = ModNone;
    std::uint32_t sym = 0;
    if (keySequenceToXkb(seq, mods, sym)) {
        m_compositor->input().registerShortcutBind(idStr, mods, sym);
        m_compositor->reconcileGlobalShortcutConflicts();
        return true;
    }
    m_compositor->input().unregisterShortcutBind(idStr);
    return false;
}

void PhosphorShortcutBackend::registerShortcut(const QString& id, const QKeySequence& defaultSeq,
                                               const QKeySequence& currentSeq, const QString& description,
                                               bool persistent)
{
    if (id.isEmpty()) {
        return;
    }
    const bool bound = syncBindToInput(id, currentSeq);
    m_records.insert(id, Record{defaultSeq, currentSeq, description, persistent, bound});
}

void PhosphorShortcutBackend::updateShortcut(const QString& id, const QKeySequence& defaultSeq,
                                             const QKeySequence& newTrigger)
{
    auto it = m_records.find(id);
    if (it == m_records.end()) {
        return;
    }
    it->defaultSeq = defaultSeq;
    it->currentSeq = newTrigger;
    it->bound = syncBindToInput(id, newTrigger);
}

void PhosphorShortcutBackend::unregisterShortcut(const QString& id)
{
    if (m_records.remove(id) == 0) {
        return;
    }
    if (m_compositor) {
        const QByteArray utf8 = id.toUtf8();
        m_compositor->input().unregisterShortcutBind(
            std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    }
}

void PhosphorShortcutBackend::flush()
{
    Q_EMIT ready();
}

std::optional<QStringList> PhosphorShortcutBackend::currentTriggers(const QString& id) const
{
    if (!m_compositor) {
        return std::nullopt;
    }
    const auto it = m_records.constFind(id);
    if (it == m_records.cend()) {
        return std::nullopt;
    }
    if (!it->bound || it->currentSeq.isEmpty()) {
        return QStringList{};
    }
    return QStringList{it->currentSeq.toString(QKeySequence::PortableText)};
}

void PhosphorShortcutBackend::onShortcutTriggered(void* userData, std::string_view id)
{
    auto* self = static_cast<PhosphorShortcutBackend*>(userData);
    if (!self) {
        return;
    }
    Q_EMIT self->activated(QString::fromUtf8(id.data(), static_cast<qsizetype>(id.size())));
}

} // namespace Phosphor

// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <core/Input.h>

#include <PhosphorShortcuts/IBackend.h>

#include <QHash>
#include <QSet>
#include <QKeySequence>
#include <QString>

#include <cstdint>
#include <optional>
#include <string_view>

namespace Phosphor {

class Compositor;

/**
 * @brief Compositor-native PhosphorShortcuts::IBackend (workspace#6 Phase 4).
 *
 * Bridges the Qt-based PhosphorShortcuts library onto Phosphor's Qt-free
 * InputManager keybind table so EngineRuntime and host binds share one
 * global shortcut grabber without KGlobalAccel or XDG Portal D-Bus.
 */
class PhosphorShortcutBackend final : public PhosphorShortcuts::IBackend
{
    Q_OBJECT
public:
    /// @p unhandledIds are the shortcuts that do nothing in this compositor. They take no key.
    explicit PhosphorShortcutBackend(Compositor* compositor, QSet<QString> unhandledIds = {},
                                     QObject* parent = nullptr);
    ~PhosphorShortcutBackend() override;

    void registerShortcut(const QString& id, const QKeySequence& defaultSeq, const QKeySequence& currentSeq,
                          const QString& description, bool persistent = true) override;
    void updateShortcut(const QString& id, const QKeySequence& defaultSeq, const QKeySequence& newTrigger) override;
    void unregisterShortcut(const QString& id) override;
    void flush() override;

    /// Detach from the compositor before the compositor is destroyed.
    void detach();

    [[nodiscard]] std::optional<QStringList> currentTriggers(const QString& id) const override;

    /// Convert a single-chord QKeySequence to canonical ModifierMask + xkb_keysym_t.
    [[nodiscard]] static bool keySequenceToXkb(const QKeySequence& seq, std::uint32_t& outMods,
                                               std::uint32_t& outKeysym) noexcept;

private:
    struct Record
    {
        QKeySequence defaultSeq;
        QKeySequence currentSeq;
        QString description;
        bool persistent = true;
        bool bound = false;
    };

    static void onShortcutTriggered(void* userData, std::string_view id);
    [[nodiscard]] bool syncBindToInput(const QString& id, const QKeySequence& seq);

    Compositor* m_compositor = nullptr;
    const QSet<QString> m_unhandledIds;
    QHash<QString, Record> m_records;
};

} // namespace Phosphor

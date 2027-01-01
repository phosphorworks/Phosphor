// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QPointer>
#include <QString>
#include <QStringList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;
class PhosphorIpcBridge;

/**
 * The `cursor` section of config.json, for the tab Look of the page Pointer (`theme`, `size`, `hideAfterInactiveMs`,
 * `hideWhenTyping`, `hardwarePolicy`, `shakeToFind`).
 */
class PointerLookDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(QString theme READ theme WRITE setTheme NOTIFY valuesChanged)
    Q_PROPERTY(int size READ size WRITE setSize NOTIFY valuesChanged)
    Q_PROPERTY(int hideAfterInactiveMs READ hideAfterInactiveMs WRITE setHideAfterInactiveMs NOTIFY valuesChanged)
    Q_PROPERTY(bool hideWhenTyping READ hideWhenTyping WRITE setHideWhenTyping NOTIFY valuesChanged)
    Q_PROPERTY(QString hardwarePolicy READ hardwarePolicy WRITE setHardwarePolicy NOTIFY valuesChanged)
    Q_PROPERTY(bool shakeToFind READ shakeToFind WRITE setShakeToFind NOTIFY valuesChanged)
    /// The names of the installed themes
    Q_PROPERTY(QStringList availableThemes READ availableThemes NOTIFY availableThemesChanged)
    /// The theme of the file is not installed. False while Phosphor does not tell its themes.
    Q_PROPERTY(bool isThemeMissing READ isThemeMissing NOTIFY isThemeMissingChanged)
    Q_PROPERTY(int minSize READ minSize CONSTANT)
    Q_PROPERTY(int maxSize READ maxSize CONSTANT)
    Q_PROPERTY(int minHideAfterInactiveMs READ minHideAfterInactiveMs CONSTANT)
    Q_PROPERTY(int maxHideAfterInactiveMs READ maxHideAfterInactiveMs CONSTANT)

public:
    explicit PointerLookDomain(PhosphorConfigStore* store, PhosphorIpcBridge* ipc = nullptr, QObject* parent = nullptr);

    [[nodiscard]] QString theme() const;
    void setTheme(const QString& theme);

    [[nodiscard]] int size() const noexcept;
    void setSize(int size);

    [[nodiscard]] int hideAfterInactiveMs() const noexcept;
    void setHideAfterInactiveMs(int ms);

    [[nodiscard]] bool hideWhenTyping() const noexcept;
    void setHideWhenTyping(bool enabled);

    [[nodiscard]] QString hardwarePolicy() const;
    void setHardwarePolicy(const QString& policy);

    [[nodiscard]] bool shakeToFind() const noexcept;
    void setShakeToFind(bool enabled);

    [[nodiscard]] QStringList availableThemes() const;
    [[nodiscard]] bool isThemeMissing() const;

    [[nodiscard]] int minSize() const noexcept;
    [[nodiscard]] int maxSize() const noexcept;
    [[nodiscard]] int minHideAfterInactiveMs() const noexcept;
    [[nodiscard]] int maxHideAfterInactiveMs() const noexcept;

    /// Reads the installed themes again
    Q_INVOKABLE void refreshThemes();

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();
    void availableThemesChanged();
    void isThemeMissingChanged();

private:
    struct CursorState
    {
        QString theme;
        int size = 24;
        int hideAfterInactiveMs = 0;
        bool hideWhenTyping = false;
        QString hardwarePolicy = QStringLiteral("auto");
        bool shakeToFind = false;

        bool operator==(const CursorState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(CursorState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeHardwarePolicy(const QString& policy);
    [[nodiscard]] static QStringList themeFolders();
    [[nodiscard]] static QStringList discoverLocalCursorThemes();
    void setAvailableThemes(const QStringList& themes, bool isFromPhosphor);
    void setStaged(const CursorState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QPointer<PhosphorIpcBridge> m_ipc;
    CursorState m_saved;
    CursorState m_staged;
    QStringList m_availableThemes;
    bool m_hasThemesOfPhosphor = false;
    quint64 m_themesRefreshGen = 0;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule

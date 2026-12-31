// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QList>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Fonts and icons page (`phosphor:appearance`), editing the
 * `appearance` section of config.json (fixed-width font,
 * subpixel rendering, font hinting, icon theme, and portal color scheme).
 */
class AppearancePageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString fixedWidthFont READ fixedWidthFont WRITE setFixedWidthFont NOTIFY stateChanged)
    Q_PROPERTY(int fixedWidthFontSize READ fixedWidthFontSize WRITE setFixedWidthFontSize NOTIFY stateChanged)
    Q_PROPERTY(QString subpixelRendering READ subpixelRendering WRITE setSubpixelRendering NOTIFY stateChanged)
    Q_PROPERTY(QString fontHinting READ fontHinting WRITE setFontHinting NOTIFY stateChanged)
    Q_PROPERTY(QString iconTheme READ iconTheme WRITE setIconTheme NOTIFY stateChanged)
    Q_PROPERTY(QString portalColorScheme READ portalColorScheme WRITE setPortalColorScheme NOTIFY stateChanged)
    Q_PROPERTY(bool portalColorSchemeInShell READ portalColorSchemeInShell CONSTANT)
    Q_PROPERTY(QStringList availableFixedWidthFonts READ availableFixedWidthFonts CONSTANT)
    Q_PROPERTY(QStringList availableIconThemes READ availableIconThemes NOTIFY iconThemesChanged)
    Q_PROPERTY(QVariantList iconThemeModel READ iconThemeModel NOTIFY iconThemesChanged)
    Q_PROPERTY(int minFontSizePt READ minFontSizePt CONSTANT)
    Q_PROPERTY(int maxFontSizePt READ maxFontSizePt CONSTANT)

public:
    AppearancePageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString fixedWidthFont() const;
    void setFixedWidthFont(const QString& family);

    [[nodiscard]] int fixedWidthFontSize() const noexcept;
    void setFixedWidthFontSize(int sizePt);

    [[nodiscard]] QString subpixelRendering() const;
    void setSubpixelRendering(const QString& mode);

    [[nodiscard]] QString fontHinting() const;
    void setFontHinting(const QString& mode);

    [[nodiscard]] QString iconTheme() const;
    void setIconTheme(const QString& theme);

    [[nodiscard]] QString portalColorScheme() const;
    void setPortalColorScheme(const QString& scheme);

    /// True when the desktop shell answers the portal. This page then does not show the row, and a reset keeps the
    /// value. Set it before the page loads.
    [[nodiscard]] bool portalColorSchemeInShell() const noexcept
    {
        return m_portalColorSchemeInShell;
    }
    void setPortalColorSchemeInShell(bool inShell) noexcept
    {
        m_portalColorSchemeInShell = inShell;
    }

    struct FontCandidate
    {
        QString family;
        bool fixedPitch = false;
        bool scalable = false;
    };

    [[nodiscard]] QStringList availableFixedWidthFonts() const;
    [[nodiscard]] static QStringList filterFixedWidthFonts(const QList<FontCandidate>& candidates);

    [[nodiscard]] QStringList availableIconThemes() const;
    [[nodiscard]] QVariantList iconThemeModel() const;
    Q_INVOKABLE void refreshIconThemes();

    [[nodiscard]] int minFontSizePt() const noexcept
    {
        return 6;
    }
    [[nodiscard]] int maxFontSizePt() const noexcept
    {
        return 36;
    }

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void stateChanged();
    void iconThemesChanged();

private:
    struct State
    {
        // Empty: the bundled font of Phosphor.Design.
        QString fixedWidthFont;
        int fixedWidthFontSize = 10;
        QString subpixelRendering = QStringLiteral("rgb");
        QString fontHinting = QStringLiteral("slight");
        QString iconTheme = QStringLiteral("breeze-dark");
        QString portalColorScheme = QStringLiteral("follow");

        bool operator==(const State&) const noexcept = default;
    };

    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    State m_saved;
    State m_staged;
    QStringList m_iconThemes;
    bool m_dirty = false;
    bool m_portalColorSchemeInShell = false;
};

} // namespace Phosphor::ControlModule

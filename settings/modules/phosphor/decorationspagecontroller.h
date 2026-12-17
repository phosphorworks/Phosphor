// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Decorations page (`phosphor:decorations`), editing the
 * `decorations` and `windows` sections of Phosphor's config.json.
 */
class DecorationsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString decorationMode READ decorationMode WRITE setDecorationMode NOTIFY valuesChanged)
    Q_PROPERTY(bool ssdEnabled READ ssdEnabled WRITE setSsdEnabled NOTIFY valuesChanged)
    Q_PROPERTY(bool compact READ compact WRITE setCompact NOTIFY valuesChanged)
    Q_PROPERTY(int titleBarHeight READ titleBarHeight WRITE setTitleBarHeight NOTIFY valuesChanged)
    Q_PROPERTY(int borderWidth READ borderWidth WRITE setBorderWidth NOTIFY valuesChanged)
    Q_PROPERTY(int inactiveBorderWidth READ inactiveBorderWidth WRITE setInactiveBorderWidth NOTIFY valuesChanged)
    Q_PROPERTY(int cornerRadius READ cornerRadius WRITE setCornerRadius NOTIFY valuesChanged)
    Q_PROPERTY(QString activeTitleColor READ activeTitleColor WRITE setActiveTitleColor NOTIFY valuesChanged)
    Q_PROPERTY(QString inactiveTitleColor READ inactiveTitleColor WRITE setInactiveTitleColor NOTIFY valuesChanged)
    Q_PROPERTY(QString activeBorderColor READ activeBorderColor WRITE setActiveBorderColor NOTIFY valuesChanged)
    Q_PROPERTY(QString inactiveBorderColor READ inactiveBorderColor WRITE setInactiveBorderColor NOTIFY valuesChanged)
    Q_PROPERTY(bool shadowEnabled READ shadowEnabled WRITE setShadowEnabled NOTIFY valuesChanged)
    Q_PROPERTY(int shadowRadius READ shadowRadius WRITE setShadowRadius NOTIFY valuesChanged)
    Q_PROPERTY(int shadowOffsetX READ shadowOffsetX WRITE setShadowOffsetX NOTIFY valuesChanged)
    Q_PROPERTY(int shadowOffsetY READ shadowOffsetY WRITE setShadowOffsetY NOTIFY valuesChanged)
    Q_PROPERTY(QString shadowColor READ shadowColor WRITE setShadowColor NOTIFY valuesChanged)
    Q_PROPERTY(QString borderPack READ borderPack WRITE setBorderPack NOTIFY valuesChanged)
    Q_PROPERTY(QString shadowPack READ shadowPack WRITE setShadowPack NOTIFY valuesChanged)
    Q_PROPERTY(QStringList surfacePackPaths READ surfacePackPaths NOTIFY valuesChanged)
    Q_PROPERTY(QString decorationTheme READ decorationTheme WRITE setDecorationTheme NOTIFY valuesChanged)
    Q_PROPERTY(bool themeFollowsPalette READ themeFollowsPalette WRITE setThemeFollowsPalette NOTIFY valuesChanged)
    Q_PROPERTY(QStringList themeSearchPaths READ themeSearchPaths NOTIFY valuesChanged)
    Q_PROPERTY(QVariantList availableDecorationThemes READ availableDecorationThemes NOTIFY themeOptionsChanged)
    Q_PROPERTY(QStringList leftButtons READ leftButtons NOTIFY valuesChanged)
    Q_PROPERTY(QStringList rightButtons READ rightButtons NOTIFY valuesChanged)
    Q_PROPERTY(QString titlebarDoubleClick READ titlebarDoubleClick WRITE setTitlebarDoubleClick NOTIFY valuesChanged)
    Q_PROPERTY(QString titlebarMiddleClick READ titlebarMiddleClick WRITE setTitlebarMiddleClick NOTIFY valuesChanged)
    Q_PROPERTY(QString titlebarWheelUp READ titlebarWheelUp WRITE setTitlebarWheelUp NOTIFY valuesChanged)
    Q_PROPERTY(QString titlebarWheelDown READ titlebarWheelDown WRITE setTitlebarWheelDown NOTIFY valuesChanged)
    Q_PROPERTY(QString floatingPlacement READ floatingPlacement WRITE setFloatingPlacement NOTIFY valuesChanged)
    Q_PROPERTY(int resizeBorderPx READ resizeBorderPx WRITE setResizeBorderPx NOTIFY valuesChanged)
    Q_PROPERTY(int snapResistancePx READ snapResistancePx WRITE setSnapResistancePx NOTIFY valuesChanged)
    Q_PROPERTY(double inactiveDimStrength READ inactiveDimStrength WRITE setInactiveDimStrength NOTIFY valuesChanged)
    Q_PROPERTY(int inactiveDimDurationMs READ inactiveDimDurationMs WRITE setInactiveDimDurationMs NOTIFY valuesChanged)
    Q_PROPERTY(bool tabIndicatorEnabled READ tabIndicatorEnabled WRITE setTabIndicatorEnabled NOTIFY valuesChanged)
    Q_PROPERTY(QString tabIndicatorStyle READ tabIndicatorStyle WRITE setTabIndicatorStyle NOTIFY valuesChanged)
    Q_PROPERTY(QString tabIndicatorEdge READ tabIndicatorEdge WRITE setTabIndicatorEdge NOTIFY valuesChanged)
    Q_PROPERTY(double tabIndicatorFraction READ tabIndicatorFraction WRITE setTabIndicatorFraction NOTIFY valuesChanged)
    Q_PROPERTY(int tabIndicatorSpacingPx READ tabIndicatorSpacingPx WRITE setTabIndicatorSpacingPx NOTIFY valuesChanged)
    Q_PROPERTY(int tabIndicatorBarThicknessPx READ tabIndicatorBarThicknessPx WRITE setTabIndicatorBarThicknessPx NOTIFY
                   valuesChanged)
    Q_PROPERTY(int tabIndicatorChipThicknessPx READ tabIndicatorChipThicknessPx WRITE setTabIndicatorChipThicknessPx
                   NOTIFY valuesChanged)
    Q_PROPERTY(int tabIndicatorChipRadiusPx READ tabIndicatorChipRadiusPx WRITE setTabIndicatorChipRadiusPx NOTIFY
                   valuesChanged)
    Q_PROPERTY(int minTitleBarHeight READ minTitleBarHeight CONSTANT)
    Q_PROPERTY(int maxTitleBarHeight READ maxTitleBarHeight CONSTANT)
    Q_PROPERTY(int minBorderWidth READ minBorderWidth CONSTANT)
    Q_PROPERTY(int maxBorderWidth READ maxBorderWidth CONSTANT)
    Q_PROPERTY(int minCornerRadius READ minCornerRadius CONSTANT)
    Q_PROPERTY(int maxCornerRadius READ maxCornerRadius CONSTANT)
    Q_PROPERTY(int minShadowRadius READ minShadowRadius CONSTANT)
    Q_PROPERTY(int maxShadowRadius READ maxShadowRadius CONSTANT)
    Q_PROPERTY(int minShadowOffset READ minShadowOffset CONSTANT)
    Q_PROPERTY(int maxShadowOffset READ maxShadowOffset CONSTANT)
    Q_PROPERTY(int minTabIndicatorFractionPercent READ minTabIndicatorFractionPercent CONSTANT)
    Q_PROPERTY(int maxTabIndicatorFractionPercent READ maxTabIndicatorFractionPercent CONSTANT)
    Q_PROPERTY(int minTabIndicatorSpacingPx READ minTabIndicatorSpacingPx CONSTANT)
    Q_PROPERTY(int maxTabIndicatorSpacingPx READ maxTabIndicatorSpacingPx CONSTANT)
    Q_PROPERTY(int minTabIndicatorThicknessPx READ minTabIndicatorThicknessPx CONSTANT)
    Q_PROPERTY(int maxTabIndicatorThicknessPx READ maxTabIndicatorThicknessPx CONSTANT)
    Q_PROPERTY(int minTabIndicatorChipRadiusPx READ minTabIndicatorChipRadiusPx CONSTANT)
    Q_PROPERTY(int maxTabIndicatorChipRadiusPx READ maxTabIndicatorChipRadiusPx CONSTANT)
    Q_PROPERTY(int minResizeBorderPx READ minResizeBorderPx CONSTANT)
    Q_PROPERTY(int maxResizeBorderPx READ maxResizeBorderPx CONSTANT)
    Q_PROPERTY(int minSnapResistancePx READ minSnapResistancePx CONSTANT)
    Q_PROPERTY(int maxSnapResistancePx READ maxSnapResistancePx CONSTANT)
    Q_PROPERTY(int minInactiveDimPercent READ minInactiveDimPercent CONSTANT)
    Q_PROPERTY(int maxInactiveDimPercent READ maxInactiveDimPercent CONSTANT)
    Q_PROPERTY(int minInactiveDimDurationMs READ minInactiveDimDurationMs CONSTANT)
    Q_PROPERTY(int maxInactiveDimDurationMs READ maxInactiveDimDurationMs CONSTANT)

public:
    DecorationsPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString decorationMode() const;
    void setDecorationMode(const QString& mode);

    [[nodiscard]] bool ssdEnabled() const noexcept;
    void setSsdEnabled(bool enabled);

    [[nodiscard]] bool compact() const noexcept;
    void setCompact(bool enabled);

    [[nodiscard]] int titleBarHeight() const noexcept;
    void setTitleBarHeight(int height);

    [[nodiscard]] int borderWidth() const noexcept;
    void setBorderWidth(int width);

    [[nodiscard]] int inactiveBorderWidth() const noexcept;
    void setInactiveBorderWidth(int width);

    [[nodiscard]] int cornerRadius() const noexcept;
    void setCornerRadius(int radius);

    [[nodiscard]] QString activeTitleColor() const;
    void setActiveTitleColor(const QString& hex);

    [[nodiscard]] QString inactiveTitleColor() const;
    void setInactiveTitleColor(const QString& hex);

    [[nodiscard]] QString activeBorderColor() const;
    void setActiveBorderColor(const QString& hex);

    [[nodiscard]] QString inactiveBorderColor() const;
    void setInactiveBorderColor(const QString& hex);

    [[nodiscard]] bool shadowEnabled() const noexcept;
    void setShadowEnabled(bool enabled);

    [[nodiscard]] int shadowRadius() const noexcept;
    void setShadowRadius(int radius);

    [[nodiscard]] int shadowOffsetX() const noexcept;
    void setShadowOffsetX(int offsetX);

    [[nodiscard]] int shadowOffsetY() const noexcept;
    void setShadowOffsetY(int offsetY);

    [[nodiscard]] QString shadowColor() const;
    void setShadowColor(const QString& hex);

    [[nodiscard]] QString borderPack() const;
    void setBorderPack(const QString& packId);

    [[nodiscard]] QString shadowPack() const;
    void setShadowPack(const QString& packId);

    [[nodiscard]] QStringList surfacePackPaths() const;
    Q_INVOKABLE bool addSurfacePackPath(const QString& path);
    Q_INVOKABLE bool removeSurfacePackPath(int index);

    [[nodiscard]] QString decorationTheme() const;
    void setDecorationTheme(const QString& themeId);

    [[nodiscard]] bool themeFollowsPalette() const noexcept;
    void setThemeFollowsPalette(bool follows);

    [[nodiscard]] QStringList themeSearchPaths() const;
    Q_INVOKABLE bool addThemeSearchPath(const QString& path);
    Q_INVOKABLE bool removeThemeSearchPath(int index);

    [[nodiscard]] QVariantList availableDecorationThemes() const;
    Q_INVOKABLE void refreshDecorationThemes();

    [[nodiscard]] QStringList leftButtons() const;
    [[nodiscard]] QStringList rightButtons() const;
    Q_INVOKABLE bool addTitlebarButton(const QString& side, const QString& button);
    Q_INVOKABLE bool removeTitlebarButton(const QString& side, int index);
    Q_INVOKABLE bool moveTitlebarButton(const QString& side, int index, int delta);
    Q_INVOKABLE bool moveTitlebarButtonToOtherSide(const QString& side, int index);

    [[nodiscard]] QString titlebarDoubleClick() const;
    void setTitlebarDoubleClick(const QString& action);

    [[nodiscard]] QString titlebarMiddleClick() const;
    void setTitlebarMiddleClick(const QString& action);

    [[nodiscard]] QString titlebarWheelUp() const;
    void setTitlebarWheelUp(const QString& action);

    [[nodiscard]] QString titlebarWheelDown() const;
    void setTitlebarWheelDown(const QString& action);

    [[nodiscard]] QString floatingPlacement() const;
    void setFloatingPlacement(const QString& policy);

    [[nodiscard]] int resizeBorderPx() const noexcept;
    void setResizeBorderPx(int px);

    [[nodiscard]] int snapResistancePx() const noexcept;
    void setSnapResistancePx(int px);

    [[nodiscard]] double inactiveDimStrength() const noexcept;
    void setInactiveDimStrength(double strength);

    [[nodiscard]] int inactiveDimDurationMs() const noexcept;
    void setInactiveDimDurationMs(int ms);

    [[nodiscard]] bool tabIndicatorEnabled() const noexcept;
    void setTabIndicatorEnabled(bool enabled);

    [[nodiscard]] QString tabIndicatorStyle() const;
    void setTabIndicatorStyle(const QString& style);

    [[nodiscard]] QString tabIndicatorEdge() const;
    void setTabIndicatorEdge(const QString& edge);

    [[nodiscard]] double tabIndicatorFraction() const noexcept;
    void setTabIndicatorFraction(double fraction);

    [[nodiscard]] int tabIndicatorSpacingPx() const noexcept;
    void setTabIndicatorSpacingPx(int spacingPx);

    [[nodiscard]] int tabIndicatorBarThicknessPx() const noexcept;
    void setTabIndicatorBarThicknessPx(int thicknessPx);

    [[nodiscard]] int tabIndicatorChipThicknessPx() const noexcept;
    void setTabIndicatorChipThicknessPx(int thicknessPx);

    [[nodiscard]] int tabIndicatorChipRadiusPx() const noexcept;
    void setTabIndicatorChipRadiusPx(int radiusPx);

    [[nodiscard]] int minTitleBarHeight() const noexcept;
    [[nodiscard]] int maxTitleBarHeight() const noexcept;
    [[nodiscard]] int minBorderWidth() const noexcept;
    [[nodiscard]] int maxBorderWidth() const noexcept;
    [[nodiscard]] int minCornerRadius() const noexcept;
    [[nodiscard]] int maxCornerRadius() const noexcept;
    [[nodiscard]] int minShadowRadius() const noexcept;
    [[nodiscard]] int maxShadowRadius() const noexcept;
    [[nodiscard]] int minShadowOffset() const noexcept;
    [[nodiscard]] int maxShadowOffset() const noexcept;
    [[nodiscard]] int minTabIndicatorFractionPercent() const noexcept;
    [[nodiscard]] int maxTabIndicatorFractionPercent() const noexcept;
    [[nodiscard]] int minTabIndicatorSpacingPx() const noexcept;
    [[nodiscard]] int maxTabIndicatorSpacingPx() const noexcept;
    [[nodiscard]] int minTabIndicatorThicknessPx() const noexcept;
    [[nodiscard]] int maxTabIndicatorThicknessPx() const noexcept;
    [[nodiscard]] int minTabIndicatorChipRadiusPx() const noexcept;
    [[nodiscard]] int maxTabIndicatorChipRadiusPx() const noexcept;
    [[nodiscard]] int minResizeBorderPx() const noexcept;
    [[nodiscard]] int maxResizeBorderPx() const noexcept;
    [[nodiscard]] int minSnapResistancePx() const noexcept;
    [[nodiscard]] int maxSnapResistancePx() const noexcept;
    [[nodiscard]] int minInactiveDimPercent() const noexcept;
    [[nodiscard]] int maxInactiveDimPercent() const noexcept;
    [[nodiscard]] int minInactiveDimDurationMs() const noexcept;
    [[nodiscard]] int maxInactiveDimDurationMs() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();
    void themeOptionsChanged();

private:
    struct DecorationsState
    {
        QString mode = QStringLiteral("server");
        bool enabled = true;
        bool compact = false;
        int titleBarHeight = 42;
        int borderWidth = 2;
        int inactiveBorderWidth = 1;
        int cornerRadius = 14;
        QString activeTitleColor = QStringLiteral("#ff0b1730");
        QString inactiveTitleColor = QStringLiteral("#ff070f22");
        QString activeBorderColor = QStringLiteral("#ff22d3ee");
        QString inactiveBorderColor = QStringLiteral("#2494a3b8");
        bool shadowEnabled = false;
        int shadowRadius = 16;
        int shadowOffsetX = 0;
        int shadowOffsetY = 4;
        QString shadowColor = QStringLiteral("#73000000");
        QString borderPack = QStringLiteral("border");
        QString shadowPack = QStringLiteral("shadow");
        QStringList surfacePackPaths;
        QString decorationTheme;
        bool themeFollowsPalette = true;
        QStringList themeSearchPaths;
        QStringList leftButtons;
        QStringList rightButtons{QStringLiteral("minimize"), QStringLiteral("maximize"), QStringLiteral("close")};
        QString titlebarDoubleClick = QStringLiteral("shade");
        QString titlebarMiddleClick = QStringLiteral("none");
        QString titlebarWheelUp = QStringLiteral("none");
        QString titlebarWheelDown = QStringLiteral("none");
        QString floatingPlacement = QStringLiteral("cascade");
        int resizeBorderPx = 8;
        int snapResistancePx = 12;
        double inactiveDimStrength = 0.0;
        int inactiveDimDurationMs = 160;
        bool tabIndicatorEnabled = true;
        QString tabIndicatorStyle = QStringLiteral("bar");
        QString tabIndicatorEdge = QStringLiteral("left");
        double tabIndicatorFraction = 0.5;
        int tabIndicatorSpacingPx = 4;
        int tabIndicatorBarThicknessPx = 4;
        int tabIndicatorChipThicknessPx = 28;
        int tabIndicatorChipRadiusPx = 6;

        bool operator==(const DecorationsState& other) const noexcept;
        bool tabIndicatorEquals(const DecorationsState& other) const noexcept;
        bool windowsEquals(const DecorationsState& other) const noexcept;
    };

    [[nodiscard]] bool loadFromStore(DecorationsState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeMode(const QString& mode);
    [[nodiscard]] static QString normalizeHexColor(const QString& color, const QString& fallback);
    [[nodiscard]] static QString normalizeTabStyle(const QString& style);
    [[nodiscard]] static QString normalizeTabEdge(const QString& edge);
    [[nodiscard]] static QString normalizeButtonName(const QString& button);
    [[nodiscard]] static QString normalizeTitlebarAction(const QString& action, const QString& fallback);
    [[nodiscard]] static QString normalizeFloatingPlacement(const QString& policy);
    void setStaged(const DecorationsState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    DecorationsState m_saved;
    DecorationsState m_staged;
    QVariantList m_availableThemes;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule

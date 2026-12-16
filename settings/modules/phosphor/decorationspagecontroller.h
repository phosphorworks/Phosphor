// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/PageController.h>

#include <QPointer>
#include <QString>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Decorations page (`phosphor:decorations`), editing the
 * `decorations` section of Phosphor's config.json.
 */
class DecorationsPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    Q_PROPERTY(QString decorationMode READ decorationMode WRITE setDecorationMode NOTIFY valuesChanged)
    Q_PROPERTY(bool ssdEnabled READ ssdEnabled WRITE setSsdEnabled NOTIFY valuesChanged)
    Q_PROPERTY(int titleBarHeight READ titleBarHeight WRITE setTitleBarHeight NOTIFY valuesChanged)
    Q_PROPERTY(int borderWidth READ borderWidth WRITE setBorderWidth NOTIFY valuesChanged)
    Q_PROPERTY(int cornerRadius READ cornerRadius WRITE setCornerRadius NOTIFY valuesChanged)
    Q_PROPERTY(bool shadowEnabled READ shadowEnabled WRITE setShadowEnabled NOTIFY valuesChanged)
    Q_PROPERTY(int shadowRadius READ shadowRadius WRITE setShadowRadius NOTIFY valuesChanged)
    Q_PROPERTY(int shadowOffsetX READ shadowOffsetX WRITE setShadowOffsetX NOTIFY valuesChanged)
    Q_PROPERTY(int shadowOffsetY READ shadowOffsetY WRITE setShadowOffsetY NOTIFY valuesChanged)
    Q_PROPERTY(QString borderPack READ borderPack WRITE setBorderPack NOTIFY valuesChanged)
    Q_PROPERTY(QString shadowPack READ shadowPack WRITE setShadowPack NOTIFY valuesChanged)
    Q_PROPERTY(int minTitleBarHeight READ minTitleBarHeight CONSTANT)
    Q_PROPERTY(int maxTitleBarHeight READ maxTitleBarHeight CONSTANT)
    Q_PROPERTY(int minBorderWidth READ minBorderWidth CONSTANT)
    Q_PROPERTY(int maxBorderWidth READ maxBorderWidth CONSTANT)
    Q_PROPERTY(int minCornerRadius READ minCornerRadius CONSTANT)
    Q_PROPERTY(int maxCornerRadius READ maxCornerRadius CONSTANT)
    Q_PROPERTY(int minShadowRadius READ minShadowRadius CONSTANT)
    Q_PROPERTY(int maxShadowRadius READ maxShadowRadius CONSTANT)

public:
    DecorationsPageController(const QString& id, PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString decorationMode() const;
    void setDecorationMode(const QString& mode);

    [[nodiscard]] bool ssdEnabled() const noexcept;
    void setSsdEnabled(bool enabled);

    [[nodiscard]] int titleBarHeight() const noexcept;
    void setTitleBarHeight(int height);

    [[nodiscard]] int borderWidth() const noexcept;
    void setBorderWidth(int width);

    [[nodiscard]] int cornerRadius() const noexcept;
    void setCornerRadius(int radius);

    [[nodiscard]] bool shadowEnabled() const noexcept;
    void setShadowEnabled(bool enabled);

    [[nodiscard]] int shadowRadius() const noexcept;
    void setShadowRadius(int radius);

    [[nodiscard]] int shadowOffsetX() const noexcept;
    void setShadowOffsetX(int offsetX);

    [[nodiscard]] int shadowOffsetY() const noexcept;
    void setShadowOffsetY(int offsetY);

    [[nodiscard]] QString borderPack() const;
    void setBorderPack(const QString& packId);

    [[nodiscard]] QString shadowPack() const;
    void setShadowPack(const QString& packId);

    [[nodiscard]] int minTitleBarHeight() const noexcept;
    [[nodiscard]] int maxTitleBarHeight() const noexcept;
    [[nodiscard]] int minBorderWidth() const noexcept;
    [[nodiscard]] int maxBorderWidth() const noexcept;
    [[nodiscard]] int minCornerRadius() const noexcept;
    [[nodiscard]] int maxCornerRadius() const noexcept;
    [[nodiscard]] int minShadowRadius() const noexcept;
    [[nodiscard]] int maxShadowRadius() const noexcept;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct DecorationsState
    {
        QString mode = QStringLiteral("server");
        bool enabled = true;
        int titleBarHeight = 42;
        int borderWidth = 2;
        int cornerRadius = 14;
        bool shadowEnabled = false;
        int shadowRadius = 16;
        int shadowOffsetX = 0;
        int shadowOffsetY = 4;
        QString borderPack = QStringLiteral("border");
        QString shadowPack = QStringLiteral("shadow");

        bool operator==(const DecorationsState& other) const = default;
    };

    [[nodiscard]] bool loadFromStore(DecorationsState& outState, QString& errorOut) const;
    [[nodiscard]] static QString normalizeMode(const QString& mode);
    void setStaged(const DecorationsState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    DecorationsState m_saved;
    DecorationsState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule

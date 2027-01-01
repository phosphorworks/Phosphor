// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <PhosphorControl/StagingDomain.h>

#include <QJsonArray>
#include <QPointer>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * The gestures of Phosphor, for the page Gestures: what swipes on a touchpad do, the actions of single gestures, and
 * the corners and edges of the screen. It is the section `gestures` of config.json.
 */
class GesturesDomain final : public PhosphorControl::StagingDomain
{
    Q_OBJECT
    Q_PROPERTY(QString swipe3Horizontal READ swipe3Horizontal WRITE setSwipe3Horizontal NOTIFY stateChanged)
    Q_PROPERTY(QString swipe3Vertical READ swipe3Vertical WRITE setSwipe3Vertical NOTIFY stateChanged)
    Q_PROPERTY(QString swipe4Horizontal READ swipe4Horizontal WRITE setSwipe4Horizontal NOTIFY stateChanged)
    Q_PROPERTY(QString swipe4Vertical READ swipe4Vertical WRITE setSwipe4Vertical NOTIFY stateChanged)
    /// The actions of single gestures: `gesture` (for example `pinch:4:in`), `text` and `target` of each.
    Q_PROPERTY(QVariantList bindings READ bindings NOTIFY stateChanged)
    Q_PROPERTY(QVariantList availableActions READ availableActions CONSTANT)
    /// The gestures that can have an action, each with `value` (for example `pinch:4:in`) and `text`
    Q_PROPERTY(QVariantList availableGestures READ availableGestures CONSTANT)
    Q_PROPERTY(int swipeDistancePx READ swipeDistancePx WRITE setSwipeDistancePx NOTIFY stateChanged)
    Q_PROPERTY(bool invertHorizontal READ invertHorizontal WRITE setInvertHorizontal NOTIFY stateChanged)
    Q_PROPERTY(bool invertVertical READ invertVertical WRITE setInvertVertical NOTIFY stateChanged)
    Q_PROPERTY(
        bool dndEdgeWorkspaceSwitch READ dndEdgeWorkspaceSwitch WRITE setDndEdgeWorkspaceSwitch NOTIFY stateChanged)
    Q_PROPERTY(int dndEdgeDelayMs READ dndEdgeDelayMs WRITE setDndEdgeDelayMs NOTIFY stateChanged)
    Q_PROPERTY(QString topLeft READ topLeft WRITE setTopLeft NOTIFY stateChanged)
    Q_PROPERTY(QString topRight READ topRight WRITE setTopRight NOTIFY stateChanged)
    Q_PROPERTY(QString bottomLeft READ bottomLeft WRITE setBottomLeft NOTIFY stateChanged)
    Q_PROPERTY(QString bottomRight READ bottomRight WRITE setBottomRight NOTIFY stateChanged)
    Q_PROPERTY(QString edgeTop READ edgeTop WRITE setEdgeTop NOTIFY stateChanged)
    Q_PROPERTY(QString edgeBottom READ edgeBottom WRITE setEdgeBottom NOTIFY stateChanged)
    Q_PROPERTY(QString edgeLeft READ edgeLeft WRITE setEdgeLeft NOTIFY stateChanged)
    Q_PROPERTY(QString edgeRight READ edgeRight WRITE setEdgeRight NOTIFY stateChanged)
    Q_PROPERTY(int hotCornerDelayMs READ hotCornerDelayMs WRITE setHotCornerDelayMs NOTIFY stateChanged)
    Q_PROPERTY(int hotCornerBarrierPx READ hotCornerBarrierPx WRITE setHotCornerBarrierPx NOTIFY stateChanged)
    Q_PROPERTY(int minSwipeDistancePx READ minSwipeDistancePx CONSTANT)
    Q_PROPERTY(int maxSwipeDistancePx READ maxSwipeDistancePx CONSTANT)
    Q_PROPERTY(int minDndEdgeDelayMs READ minDndEdgeDelayMs CONSTANT)
    Q_PROPERTY(int maxDndEdgeDelayMs READ maxDndEdgeDelayMs CONSTANT)
    Q_PROPERTY(int minHotCornerDelayMs READ minHotCornerDelayMs CONSTANT)
    Q_PROPERTY(int maxHotCornerDelayMs READ maxHotCornerDelayMs CONSTANT)
    Q_PROPERTY(int minHotCornerBarrierPx READ minHotCornerBarrierPx CONSTANT)
    Q_PROPERTY(int maxHotCornerBarrierPx READ maxHotCornerBarrierPx CONSTANT)

    /// The defaults of the settings, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)

public:
    explicit GesturesDomain(PhosphorConfigStore* store, QObject* parent = nullptr);

    [[nodiscard]] QString swipe3Horizontal() const;
    void setSwipe3Horizontal(const QString& value);

    [[nodiscard]] QString swipe3Vertical() const;
    void setSwipe3Vertical(const QString& value);

    [[nodiscard]] QString swipe4Horizontal() const;
    void setSwipe4Horizontal(const QString& value);

    [[nodiscard]] QString swipe4Vertical() const;
    void setSwipe4Vertical(const QString& value);

    [[nodiscard]] QVariantList bindings() const;
    [[nodiscard]] QVariantList availableActions() const;
    [[nodiscard]] QVariantList availableGestures() const;
    /// Run a compositor action on a gesture. It replaces the action that the gesture has. False for a gesture or
    /// an action that the compositor does not know.
    Q_INVOKABLE bool setBinding(const QString& gesture, const QString& action);
    Q_INVOKABLE bool removeBinding(int index);

    [[nodiscard]] int swipeDistancePx() const noexcept;
    void setSwipeDistancePx(int value);

    [[nodiscard]] bool invertHorizontal() const noexcept;
    void setInvertHorizontal(bool value);

    [[nodiscard]] bool invertVertical() const noexcept;
    void setInvertVertical(bool value);

    [[nodiscard]] bool dndEdgeWorkspaceSwitch() const noexcept;
    void setDndEdgeWorkspaceSwitch(bool value);

    [[nodiscard]] int dndEdgeDelayMs() const noexcept;
    void setDndEdgeDelayMs(int value);

    [[nodiscard]] QString topLeft() const;
    void setTopLeft(const QString& value);

    [[nodiscard]] QString topRight() const;
    void setTopRight(const QString& value);

    [[nodiscard]] QString bottomLeft() const;
    void setBottomLeft(const QString& value);

    [[nodiscard]] QString bottomRight() const;
    void setBottomRight(const QString& value);

    [[nodiscard]] QString edgeTop() const;
    void setEdgeTop(const QString& value);

    [[nodiscard]] QString edgeBottom() const;
    void setEdgeBottom(const QString& value);

    [[nodiscard]] QString edgeLeft() const;
    void setEdgeLeft(const QString& value);

    [[nodiscard]] QString edgeRight() const;
    void setEdgeRight(const QString& value);

    [[nodiscard]] int hotCornerDelayMs() const noexcept;
    void setHotCornerDelayMs(int value);

    [[nodiscard]] int hotCornerBarrierPx() const noexcept;
    void setHotCornerBarrierPx(int value);

    [[nodiscard]] int minSwipeDistancePx() const noexcept
    {
        return 40;
    }
    [[nodiscard]] int maxSwipeDistancePx() const noexcept
    {
        return 400;
    }
    [[nodiscard]] int minDndEdgeDelayMs() const noexcept
    {
        return 100;
    }
    [[nodiscard]] int maxDndEdgeDelayMs() const noexcept
    {
        return 2000;
    }
    [[nodiscard]] int minHotCornerDelayMs() const noexcept
    {
        return 0;
    }
    [[nodiscard]] int maxHotCornerDelayMs() const noexcept
    {
        return 2000;
    }
    [[nodiscard]] int minHotCornerBarrierPx() const noexcept
    {
        return 0;
    }
    [[nodiscard]] int maxHotCornerBarrierPx() const noexcept
    {
        return 64;
    }

    [[nodiscard]] QVariantMap defaults() const;
    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void stateChanged();

private:
    struct State
    {
        QString swipe3Horizontal = QStringLiteral("scrolling-pan");
        QString swipe3Vertical = QStringLiteral("none");
        QString swipe4Horizontal = QStringLiteral("workspace-switch");
        QString swipe4Vertical = QStringLiteral("overview");
        QJsonArray bindings; ///< As in the file, so that commands and ids of the user stay
        int swipeDistancePx = 120;
        bool invertHorizontal = false;
        bool invertVertical = false;
        bool dndEdgeWorkspaceSwitch = true;
        int dndEdgeDelayMs = 450;
        QString topLeft = QStringLiteral("none");
        QString topRight = QStringLiteral("none");
        QString bottomLeft = QStringLiteral("none");
        QString bottomRight = QStringLiteral("none");
        QString edgeTop = QStringLiteral("none");
        QString edgeBottom = QStringLiteral("none");
        QString edgeLeft = QStringLiteral("none");
        QString edgeRight = QStringLiteral("none");
        int hotCornerDelayMs = 150;
        int hotCornerBarrierPx = 8;

        bool operator==(const State&) const = default;
    };

    [[nodiscard]] bool loadFromStore(State& outState, QString& errorOut) const;
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    State m_saved;
    State m_staged;
    QVariantMap m_defaults;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule

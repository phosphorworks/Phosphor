// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "keyboardcatalog.h"

#include <PhosphorControl/PageController.h>

#include <QJsonObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <optional>

namespace Phosphor::ControlModule {

class PhosphorConfigStore;

/**
 * Controller for the Keyboard page (`phosphor:keyboard`): the keyboard settings in the `input` section of config.json
 * (`xkbLayout`, `xkbVariant`, `xkbModel`, `xkbRules`, `xkbOptions`, `layoutToggleShortcut`, `composeKey`,
 * `perWindowLayout`, `numlockOnStartup`, `repeatRate`, `repeatDelayMs`).
 */
class KeyboardPageController final : public PhosphorControl::PageController
{
    Q_OBJECT
    /// The names of the layouts in their order
    Q_PROPERTY(QStringList layouts READ layouts NOTIFY valuesChanged)
    /// A keyboard can have four layouts.
    Q_PROPERTY(bool canAddLayout READ canAddLayout NOTIFY valuesChanged)
    Q_PROPERTY(
        QString layoutToggleShortcut READ layoutToggleShortcut WRITE setLayoutToggleShortcut NOTIFY valuesChanged)
    Q_PROPERTY(bool perWindowLayout READ perWindowLayout WRITE setPerWindowLayout NOTIFY valuesChanged)
    /// The model, or an empty text with the automatic one
    Q_PROPERTY(QString keyboardModel READ keyboardModel WRITE setKeyboardModel NOTIFY valuesChanged)
    /// The models of the system, each { value, text }
    Q_PROPERTY(QVariantList keyboardModels READ keyboardModels CONSTANT)
    Q_PROPERTY(QString keyboardModelText READ keyboardModelText NOTIFY valuesChanged)
    /// The file selects a model or a set of rules.
    Q_PROPERTY(bool hasKeyboardModel READ hasKeyboardModel NOTIFY valuesChanged)
    Q_PROPERTY(QString composeKey READ composeKey WRITE setComposeKey NOTIFY valuesChanged)
    Q_PROPERTY(QStringList keyboardOptions READ keyboardOptions WRITE setKeyboardOptions NOTIFY valuesChanged)
    Q_PROPERTY(bool numlockOnStartup READ numlockOnStartup WRITE setNumlockOnStartup NOTIFY valuesChanged)
    Q_PROPERTY(int repeatRate READ repeatRate WRITE setRepeatRate NOTIFY valuesChanged)
    Q_PROPERTY(int repeatDelayMs READ repeatDelayMs WRITE setRepeatDelayMs NOTIFY valuesChanged)
    Q_PROPERTY(int minRepeatRate READ minRepeatRate CONSTANT)
    Q_PROPERTY(int maxRepeatRate READ maxRepeatRate CONSTANT)
    Q_PROPERTY(int minRepeatDelayMs READ minRepeatDelayMs CONSTANT)
    Q_PROPERTY(int maxRepeatDelayMs READ maxRepeatDelayMs CONSTANT)
    /// The defaults of the settings of this page, by the names of the properties
    Q_PROPERTY(QVariantMap defaults READ defaults CONSTANT)

public:
    /// @p folders have the keyboard data, as libxkbcommon reads them.
    KeyboardPageController(const QString& id, PhosphorConfigStore* store, const QStringList& folders,
                           QObject* parent = nullptr);

    [[nodiscard]] QStringList layouts() const;
    [[nodiscard]] bool canAddLayout() const noexcept;
    [[nodiscard]] QString layoutToggleShortcut() const;
    void setLayoutToggleShortcut(const QString& shortcut);
    [[nodiscard]] bool perWindowLayout() const noexcept;
    void setPerWindowLayout(bool enabled);
    [[nodiscard]] QString keyboardModel() const;
    /// An empty @p model also goes back to the usual rules.
    void setKeyboardModel(const QString& model);
    [[nodiscard]] QVariantList keyboardModels() const;
    [[nodiscard]] QString keyboardModelText() const;
    [[nodiscard]] bool hasKeyboardModel() const;
    [[nodiscard]] QString composeKey() const;
    void setComposeKey(const QString& key);
    [[nodiscard]] QStringList keyboardOptions() const;
    void setKeyboardOptions(const QStringList& options);
    [[nodiscard]] bool numlockOnStartup() const noexcept;
    void setNumlockOnStartup(bool enabled);
    [[nodiscard]] int repeatRate() const noexcept;
    void setRepeatRate(int rate);
    [[nodiscard]] int repeatDelayMs() const noexcept;
    void setRepeatDelayMs(int delayMs);
    [[nodiscard]] int minRepeatRate() const noexcept;
    [[nodiscard]] int maxRepeatRate() const noexcept;
    [[nodiscard]] int minRepeatDelayMs() const noexcept;
    [[nodiscard]] int maxRepeatDelayMs() const noexcept;
    [[nodiscard]] QVariantMap defaults() const;

    /// The layouts of the system that are not in the list, each { value, text }
    Q_INVOKABLE QVariantList otherLayouts() const;
    /// Adds the layout with the `value` of otherLayouts()
    Q_INVOKABLE bool addLayout(const QString& value);
    /// A keyboard always has a layout, so the last one stays.
    Q_INVOKABLE bool removeLayout(int index);
    Q_INVOKABLE bool moveLayout(int from, int to);
    /// The options of the system, each { value, text, group, single }. Of a `single` group, one option can be on. The
    /// options of the file that the system does not have come first, with no group.
    Q_INVOKABLE QVariantList otherOptions() const;
    /// The name of an option of the keyboard, for example of a shortcut that is not in the list of the page
    Q_INVOKABLE QString optionText(const QString& option) const;

    [[nodiscard]] bool isDirty() const override;
    [[nodiscard]] bool supportsReset() const override;

public Q_SLOTS:
    void apply() override;
    void discard() override;
    void resetToDefaults() override;

Q_SIGNALS:
    void valuesChanged();

private:
    struct KeyboardState
    {
        QList<KeyboardLayout> layouts{{.layout = QStringLiteral("us"), .variant = {}}};
        QString layoutToggleShortcut;
        bool perWindowLayout = false;
        QString model;
        QString rules;
        QString composeKey;
        QStringList options;
        bool numlockOnStartup = false;
        int repeatRate = 25;
        int repeatDelayMs = 600;

        bool operator==(const KeyboardState& other) const = default;
    };

    [[nodiscard]] const KeyboardCatalog& catalog() const;
    [[nodiscard]] bool loadFromStore(KeyboardState& outState, QString& errorOut) const;
    void setStaged(const KeyboardState& next);
    void updateDirty();

    QPointer<PhosphorConfigStore> m_store;
    QStringList m_folders;
    /// The page reads it when it opens, and not when the settings app starts.
    mutable std::optional<KeyboardCatalog> m_catalog;
    KeyboardState m_saved;
    KeyboardState m_staged;
    bool m_dirty = false;
};

} // namespace Phosphor::ControlModule

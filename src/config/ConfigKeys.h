// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1StringView>
#include <QList>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <expected>
#include <functional>
#include <span>

namespace Phosphor {

/// One setting of config.json that has one value. The entries of a list, for example of `binds`, are no settings.
struct ConfigKey
{
    enum class Type : std::uint8_t {
        Bool,
        WholeNumber,
        Number,
        Text,
        Word,
        /// isGood() decides.
        Other,
    };

    /// The names from the root to the key: "input.mouse.accelSpeed"
    QLatin1StringView path;
    Type type = Type::Bool;
    double min = 0;
    double max = 0;
    /// The allowed words of a Word, with ", " between them. isGood() also takes other forms of some of them.
    QLatin1StringView words{};
    bool (*isGood)(const QJsonValue& value) = nullptr;
    /// What an Other must be: "a list of texts"
    QLatin1StringView form{};
};

[[nodiscard]] std::span<const ConfigKey> configKeys();

/// Whether the entries of the setting @p key have keys of their own, for example `binds`
[[nodiscard]] bool isEntryList(const ConfigKey& key);

/// The first name of the setting @p path, which can have several: "startup.execOnce" for "startup.exec_once"
[[nodiscard]] QString firstSpelling(const QString& path);

/// The setting with the first name @p path, or the reason why there is none. The reason names the settings nearby.
[[nodiscard]] std::expected<const ConfigKey*, QString> findConfigKey(const QString& path);

/// Why @p value is wrong for @p key, with the path of the key: "render.vfrIdle must be true or false". It is empty for
/// a good value.
[[nodiscard]] QString wrongValueReason(const ConfigKey& key, const QJsonValue& value);

/// Like wrongValueReason(), and it also looks into the entries of a list and at the variables of the environment. A key
/// that an entry does not have is a mistake too, unless the entries of @p present already have one with this name.
[[nodiscard]] QString settingMistake(const ConfigKey& key, const QJsonValue& value, const QJsonValue& present);

/// The value of @p key in @p root, also in another spelling. It is undefined when @p root has no good one.
[[nodiscard]] QJsonValue configValue(const QJsonObject& root, const ConfigKey& key);

/// @p root with @p value for @p key, in the first spelling. An undefined value takes the setting out. All else stays as
/// it is. It fails when a section on the way is no object, because the value would replace what the user wrote there.
[[nodiscard]] std::expected<QJsonObject, QString> withConfigValue(const QJsonObject& root, const ConfigKey& key,
                                                                  const QJsonValue& value);

struct ConfigMistake
{
    /// What the program does without the wrong part
    enum class Remedy : std::uint8_t {
        /// It uses the value from before, or the default.
        Value,
        /// It keeps the version of the list entry from before.
        KeepsEntry,
        /// It leaves the list entry out, because there is no version from before.
        LeavesOut,
    };

    /// The keys from the root, with the number of a list entry from 0: "binds[2]"
    QString path;
    QString reason;
    Remedy remedy = Remedy::Value;

    bool operator==(const ConfigMistake&) const = default;
};

struct CheckedConfig
{
    /// The settings with no wrong value
    QJsonObject root;
    QList<ConfigMistake> mistakes;
};

/// Checks each key of the table in @p root. A wrong value gives way to the one in @p used, which is the root of the
/// check before. When that has none, the key goes away and its default counts. A good value in another spelling of the
/// key, for example `startup.exec_once`, comes before both. The same goes for a wrong entry of a
/// list and for a variable of `startup.environment`. An entry finds its version from before by its own key, for example
/// the shortcut or the name of the output, and not by its place. Each wrong entry gives one mistake.
[[nodiscard]] CheckedConfig checkConfig(const QJsonObject& root, const QJsonObject& used);

/// The keys of @p root that no part of the table names, also those in the entries of the lists
[[nodiscard]] QStringList unknownConfigKeys(const QJsonObject& root);

/// What is wrong in a file, for config.validate and for the settings pages. Each line has a `path`, a `severity` and a
/// `message`.
struct ConfigReport
{
    QVariantList errors;
    QVariantList warnings;
};
[[nodiscard]] ConfigReport configReport(const QJsonObject& root);

/// Why @p entry is wrong in the list @p path, for example "binds". It is empty for a good entry.
[[nodiscard]] QString listEntryMistake(QLatin1StringView path, const QJsonValue& entry);

/// What tells @p entry from the others in the list @p path, for example the keys of a binding in one spelling. It is
/// empty when the entry does not say.
[[nodiscard]] QString listEntryIdentity(QLatin1StringView path, const QJsonValue& entry);

/// Whether @p value is a command: text, or a list of texts
[[nodiscard]] bool isCommand(const QJsonValue& value);

/// @p root with one spelling for each setting that has several: the first name has the value that counts. It changes
/// only the settings whose first name @p isIncluded accepts.
[[nodiscard]] QJsonObject withOneSpelling(const QJsonObject& root,
                                          const std::function<bool(const QString& path)>& isIncluded = {});

/// The JSON Schema of the keys, by section: the `properties` of the root
[[nodiscard]] QVariantMap configKeysSchema();

/// Whether @p combo is a shortcut, a mouse button, the wheel or a switch that a key binding can have
[[nodiscard]] bool isKeyCombination(const QString& combo);

/// Whether the user can set the variable @p name for the programs of the session. Phosphor sets some variables itself,
/// and a program loader or a shell reads others.
[[nodiscard]] bool isValidEnvironmentName(const QString& name) noexcept;

/// The number of an output transform (0 to 7) from its number or its name.
[[nodiscard]] bool parseOutputTransformValue(const QJsonValue& value, std::int32_t& outTransform);

} // namespace Phosphor

// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <ipc/IpcTargetContext.h>

#include <PhosphorIpc/IpcProtocol.h>
#include <PhosphorIpc/IpcRouter.h>

#include <QJsonArray>
#include <QJsonValue>
#include <QList>
#include <QString>

#include <initializer_list>
#include <optional>

/// The parts of the tables that describe the IPC functions and events. The lock check, `phosphorctl help`, the man page
/// and docs/phosphorctl.md read these tables.
namespace Phosphor::IpcTables {

using PhosphorIpc::IpcArgumentInfo;
using PhosphorIpc::IpcErrorInfo;
using PhosphorIpc::IpcEventInfo;
using PhosphorIpc::IpcFunctionInfo;
using PhosphorIpc::IpcResultField;
using PhosphorIpc::IpcResultInfo;

inline constexpr auto Refused = PhosphorIpc::IpcLockClass::Refused;
inline constexpr auto Reduced = PhosphorIpc::IpcLockClass::Reduced;
inline constexpr auto Allowed = PhosphorIpc::IpcLockClass::Allowed;
inline constexpr auto Saved = PhosphorIpc::IpcEffect::Saved;
inline constexpr auto Temporary = PhosphorIpc::IpcEffect::Temporary;

/// The functions and events of one target.
struct Table
{
    QString target;
    QList<IpcFunctionInfo> functions;
    QList<IpcEventInfo> events;
};

[[nodiscard]] QList<Table> sessionTables(); ///< binds, config, plugins, session and shortcuts
[[nodiscard]] QList<Table> displayTables(); ///< accessibility, effects, input, outputs and test
[[nodiscard]] QList<Table> windowTables(); ///< windows and workspaces

[[nodiscard]] inline IpcArgumentInfo argument(const char* name, const char* description,
                                              const QJsonValue& defaultValue = QJsonValue(QJsonValue::Undefined))
{
    return {.name = QString::fromLatin1(name),
            .description = QString::fromLatin1(description),
            .defaultValue = defaultValue};
}

[[nodiscard]] inline IpcArgumentInfo choice(const char* name, const char* description,
                                            std::initializer_list<const char*> values,
                                            const QJsonValue& defaultValue = QJsonValue(QJsonValue::Undefined))
{
    IpcArgumentInfo info = argument(name, description, defaultValue);
    for (const char* const value : values) {
        info.allowedValues.append(QString::fromLatin1(value));
    }
    return info;
}

[[nodiscard]] inline IpcArgumentInfo number(const char* name, const char* description, std::optional<double> minimum,
                                            std::optional<double> maximum, const char* unit = "",
                                            const QJsonValue& defaultValue = QJsonValue(QJsonValue::Undefined))
{
    IpcArgumentInfo info = argument(name, description, defaultValue);
    info.minimum = minimum;
    info.maximum = maximum;
    info.unit = QString::fromLatin1(unit);
    return info;
}

[[nodiscard]] inline IpcResultField field(const char* name, const char* type, const char* description = "",
                                          const char* unit = "")
{
    return {.name = QString::fromLatin1(name),
            .description = QString::fromLatin1(description),
            .type = QString::fromLatin1(type),
            .unit = QString::fromLatin1(unit)};
}

/// A field that no answer has while the session is locked.
[[nodiscard]] inline IpcResultField privateField(const char* name, const char* type, const char* description)
{
    IpcResultField info = field(name, type, description);
    info.isPrivate = true;
    return info;
}

[[nodiscard]] inline IpcResultInfo result(const char* description, const QList<IpcResultField>& fields = {})
{
    return {.description = QString::fromLatin1(description), .fields = fields};
}

[[nodiscard]] inline IpcErrorInfo error(const char* code, const char* description)
{
    return {.code = QString::fromLatin1(code), .description = QString::fromLatin1(description)};
}

[[nodiscard]] inline IpcFunctionInfo function(const char* name, PhosphorIpc::IpcLockClass lockClass,
                                              const char* description, const QList<IpcArgumentInfo>& arguments = {},
                                              const IpcResultInfo& answer = {}, const QList<IpcErrorInfo>& errors = {},
                                              std::optional<PhosphorIpc::IpcEffect> effect = {})
{
    return {.name = QString::fromLatin1(name),
            .lockClass = lockClass,
            .description = QString::fromLatin1(description),
            .arguments = arguments,
            .result = answer,
            .errors = errors,
            .effect = effect};
}

/// @p query is the function of the target that returns the state that the event tells about.
[[nodiscard]] inline IpcEventInfo event(const char* name, const char* description,
                                        const QList<IpcArgumentInfo>& arguments = {}, const char* query = "")
{
    return {.name = QString::fromLatin1(name),
            .description = QString::fromLatin1(description),
            .arguments = arguments,
            .query = QString::fromLatin1(query)};
}

[[nodiscard]] inline IpcErrorInfo invalidArgument(const char* description = "A value is not possible.")
{
    return error(PhosphorIpc::ErrorCode::InvalidArg, description);
}

[[nodiscard]] inline IpcErrorInfo notSupported(const char* description)
{
    return error(PhosphorIpc::ErrorCode::NotSupported, description);
}

[[nodiscard]] inline IpcErrorInfo noOutput()
{
    return error(PhosphorIpc::ErrorCode::NoOutput, "There is no such output.");
}

[[nodiscard]] inline IpcErrorInfo noWindow()
{
    return error(PhosphorIpc::ErrorCode::NoWindow, "There is no such window, or no window is active.");
}

[[nodiscard]] inline IpcErrorInfo noWorkspace()
{
    return error(PhosphorIpc::ErrorCode::NoWorkspace, "There is no such workspace.");
}

} // namespace Phosphor::IpcTables

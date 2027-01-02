// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>
#include <memory>

namespace PhosphorConfig {
class JsonBackend;
}

class QSaveFile;

namespace Phosphor::ControlModule {

/**
 * Shared reader and atomic writer for Phosphor's JSON configuration file
 * ($XDG_CONFIG_HOME/phosphor/config.json, redirected by ModuleHost in tests).
 *
 * Operates through the shared PhosphorConfig::JsonBackend so unreadable or
 * malformed files are never clobbered, concurrent edits merge cleanly, and
 * unrelated sections stay intact. It sends nothing after a save, because a
 * running Phosphor follows the file.
 */
class PhosphorConfigStore final : public QObject
{
    Q_OBJECT

public:
    PhosphorConfigStore(PhosphorConfig::JsonBackend* sharedBackend, QObject* parent = nullptr);
    PhosphorConfigStore(QString configPath, QObject* parent = nullptr);
    ~PhosphorConfigStore() override;

    [[nodiscard]] static QString defaultConfigPath();

    [[nodiscard]] QString configPath() const;

    /// Why @p file was not written. @p cannotWrite replaces a reason of Qt that names the path. The log has that
    /// reason.
    [[nodiscard]] static QString writeProblem(const QSaveFile& file, const QString& cannotWrite);

    /// Reload and snapshot the JSON root. Returns false without modifying
    /// @p outRoot when the file exists but cannot be opened or parsed.
    [[nodiscard]] bool readRoot(QJsonObject& outRoot, QString& errorOut) const;
    /// The section, with the first spelling of each setting
    [[nodiscard]] bool readSectionObject(const QString& section, QJsonObject& outObj, QString& errorOut) const;
    [[nodiscard]] bool readSectionArray(const QString& section, QJsonArray& outArr, QString& errorOut) const;

    bool writeSectionObject(const QString& section, const QJsonObject& obj, QString& errorOut);
    bool writeSectionArray(const QString& section, const QJsonArray& arr, QString& errorOut);
    bool mutateRoot(const std::function<void(QJsonObject&)>& mutator, const QString& sectionLabel, QString& errorOut);
    /// Saves what the user changed on a page. @p writeShown writes the settings as the page read them.
    /// @p writeEdited writes them as they are now. Only the difference goes into the file.
    bool saveChanges(const std::function<void(QJsonObject&)>& writeShown,
                     const std::function<void(QJsonObject&)>& writeEdited, const QString& sectionLabel,
                     QString& errorOut);
    /// saveChanges() for a page with one section. @p write puts a state of the page into the section.
    template<typename State, typename Write>
    bool saveSection(const QString& section, const State& shown, const State& edited, const Write& write,
                     QString& errorOut)
    {
        const auto writer = [&section, &write](const State& state) {
            return [&section, &write, &state](QJsonObject& root) {
                QJsonObject object = root.value(section).toObject();
                write(state, object);
                if (object.isEmpty()) {
                    root.remove(section);
                } else {
                    root.insert(section, object);
                }
            };
        };
        return saveChanges(writer(shown), writer(edited), section, errorOut);
    }
    /// Atomically replace the entire JSON root without reading the current file first.
    /// Used by validated config import so a valid backup can recover a corrupt config.json.
    bool replaceRootDirect(const QJsonObject& root, const QString& sectionLabel, QString& errorOut);

Q_SIGNALS:
    void fileWritten(const QString& section);

private:
    /// Why the file cannot be read, as a sentence for the user. @p reason is the text of the backend, with the path. It
    /// goes into the log, because reload() does not log it.
    [[nodiscard]] QString readProblem(const QString& reason) const;

    std::unique_ptr<PhosphorConfig::JsonBackend> m_ownedBackend;
    PhosphorConfig::JsonBackend* m_backend = nullptr;
};

} // namespace Phosphor::ControlModule

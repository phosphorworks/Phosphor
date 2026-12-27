// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

// Mistakes in config.json: which value counts in the place of a wrong one, and what the user reads about it.

#include <config/ConfigFileNotice.h>
#include <config/ConfigKeys.h>
#include <config/PhosphorConfig.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>

using namespace Phosphor;

namespace {

QJsonObject json(const QByteArray& text)
{
    return QJsonDocument::fromJson(text).object();
}

QStringList reasons(const CheckedConfig& checked)
{
    QStringList all;
    for (const ConfigMistake& mistake : checked.mistakes) {
        all.append(mistake.reason);
    }
    return all;
}

QJsonObject withValue(const QString& path, const QJsonValue& value)
{
    const QStringList names = path.split(u'.');
    QJsonValue inner = value;
    for (auto name = names.crbegin(); name != names.crend(); ++name) {
        inner = QJsonObject{{*name, inner}};
    }
    return inner.toObject();
}

struct ConfigFile
{
    QTemporaryDir dir;
    QString path = dir.filePath(QStringLiteral("config.json"));

    bool save(const QByteArray& text) const
    {
        QSaveFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit();
    }
};

} // namespace

class TestConfigMistakes : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void eachSettingHasAGoodDefaultAndTakesIt()
    {
        ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        QStringList wrong;
        for (const ConfigKey& key : configKeys()) {
            const QString path(key.path);
            if (firstSpelling(path) != path) {
                QVERIFY(!findConfigKey(path));
                continue;
            }
            const auto found = findConfigKey(path);
            QVERIFY(found);
            QCOMPARE((*found)->path, key.path);
            const ConfigSetting before = config.setting(key);
            QVERIFY2(!before.isSaved && before.value == before.defaultValue, qPrintable(path));
            // These have no value until the user gives one.
            if (before.value.isNull()) {
                if (!path.endsWith(QStringLiteral(".calibrationMatrix"))
                    && !path.startsWith(QStringLiteral("display.newOutputFallback."))) {
                    wrong.append(path + QStringLiteral(" has no default"));
                }
                continue;
            }
            const auto done = config.changeSetting(key, before.value, false);
            if (!done) {
                wrong.append(path + QStringLiteral(": ") + done.error().reason);
            } else if (config.setting(key).value != before.value) {
                wrong.append(path + QStringLiteral(" does not keep its value"));
            }
            QVERIFY(config.changeSetting(key, QJsonValue::Undefined, false));
        }
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(u'\n')));
        QVERIFY(!QFile::exists(file.path));
    }

    void theRuleForNewOutputsEndsWithItsLastSetting()
    {
        ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        for (const bool persists : {false, true}) {
            const ConfigKey& scale = **findConfigKey(QStringLiteral("display.newOutputFallback.scale"));
            QVERIFY(config.changeSetting(scale, 2, persists));
            QVERIFY(config.data().newOutputFallback.configured);
            QCOMPARE(config.setting(scale).value, QJsonValue(2));
            QVERIFY(config.setting(scale).defaultValue.isNull());
            QVERIFY(config.changeSetting(scale, QJsonValue::Undefined, persists));
            QVERIFY(!config.data().newOutputFallback.configured);
        }
        QVERIFY(config.reload());
        QVERIFY(!config.data().newOutputFallback.configured);
    }

    void theValueIsTheOneInUse()
    {
        ConfigFile file;
        QVERIFY(file.save(R"({"cursor": {"size": "big"}, "input": {"tablet": {"regionW": 1}}, "effects": 5})"));
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        const auto key = [](const char* path) -> const ConfigKey& {
            return **findConfigKey(QString::fromLatin1(path));
        };
        // A wrong value is not saved.
        QVERIFY(!config.setting(key("cursor.size")).isSaved);
        // The place of the region limits its size.
        QCOMPARE(config.setting(key("input.tablet.regionW")).value, QJsonValue(1));
        QVERIFY(config.changeSetting(key("input.tablet.regionX"), 0.75, false));
        QCOMPARE(config.setting(key("input.tablet.regionW")).value, QJsonValue(0.25));

        // The user corrects the file, and Phosphor did not read it again.
        QVERIFY(!config.changeSetting(key("effects.blurRadiusPx"), 5, true));
        QVERIFY(file.save("{ not json"));
        QVERIFY(!config.reload());
        QVERIFY(!config.lastError().isEmpty());
        QVERIFY(file.save(R"({"effects": {"windowAnimMs": 70}})"));
        const auto done = config.changeSetting(key("effects.blurRadiusPx"), 5, true);
        QVERIFY2(done, qPrintable(done.error_or(ConfigChangeError{}).reason));
        QCOMPARE(config.data().effects.blurRadiusPx, 5);
        QVERIFY(config.lastError().isEmpty());
        QVERIFY(!config.setting(key("useDefaultBinds")).isSaved);
        const QJsonArray matrix{0.9, 0, 0, 0, 0.9, 0};
        QVERIFY(config.changeSetting(key("input.tablet.calibrationMatrix"), matrix, false));
        QCOMPARE(config.setting(key("input.tablet.calibrationMatrix")).value, QJsonValue(matrix));
        QVERIFY(config.reload());
        QCOMPARE(config.data().effects.windowAnimMs, 70U);
        QCOMPARE(config.data().effects.blurRadiusPx, 5);
    }

    void aKeymapThatDoesNotExistIsRefused()
    {
        ConfigFile file;
        QVERIFY(file.save(R"({"input": {"xkbLayout": "nolayout", "xkbVariant": "novariant"}})"));
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        const ConfigKey& layout = **findConfigKey(QStringLiteral("input.xkbLayout"));
        const ConfigKey& variant = **findConfigKey(QStringLiteral("input.xkbVariant"));
        // Both are wrong, and one change after the other corrects them.
        QVERIFY(!config.changeSetting(layout, QStringLiteral("alsonone"), true));
        QVERIFY(config.changeSetting(layout, QStringLiteral("de"), true));
        QVERIFY(config.changeSetting(variant, QStringLiteral("nodeadkeys"), true));
        const auto done = config.changeSetting(variant, QStringLiteral("novariant"), true);
        QVERIFY(!done);
        QCOMPARE(done.error().kind, ConfigChangeError::Kind::WrongValue);
        QCOMPARE(config.data().keyboard.variant, std::string("nodeadkeys"));

        // The command line gave another layout, and that one has no such variant.
        KeyboardConfig inUse = config.data().keyboard;
        inUse.layout = "us";
        inUse.variant.clear();
        QVERIFY(!config.changeSetting(variant, QStringLiteral("neo"), true, inUse));
        QVERIFY(config.changeSetting(variant, QStringLiteral("neo"), true));

        // The file must also be good after the end of a temporary layout.
        QVERIFY(config.changeSetting(variant, QJsonValue::Undefined, true));
        QVERIFY(config.changeSetting(layout, QJsonValue::Undefined, true));
        QVERIFY(config.changeSetting(layout, QStringLiteral("de"), false));
        QVERIFY(!config.changeSetting(variant, QStringLiteral("neo"), true));
        QVERIFY(config.changeSetting(variant, QStringLiteral("neo"), false));
    }

    void onlyAGoodFileTurnsTheWatchOnAgain()
    {
        ConfigFile file;
        QVERIFY(file.save(R"({"configWatchReload": false})"));
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        QVERIFY(!config.fileTurnsWatchOn());
        for (const char* const text :
             {"", "{ not json", R"({"configWatchReload": true)", R"({"configWatchReload": "yes"})",
              R"({"configWatchReload": false, "cursor": {"size": 40}})"}) {
            QVERIFY(file.save(text));
            QVERIFY2(!config.fileTurnsWatchOn(), text);
        }
        QVERIFY(QFile::remove(file.path));
        QVERIFY(!config.fileTurnsWatchOn());
        for (const char* const text : {R"({"configWatchReload": true})", "{}"}) {
            QVERIFY(file.save(text));
            QVERIFY2(config.fileTurnsWatchOn(), text);
        }
        // The file had it on before, and a temporary value turned it off.
        QVERIFY(config.reload());
        QVERIFY(config.changeSetting(**findConfigKey(QStringLiteral("configWatchReload")), false, false));
        QVERIFY(file.save(R"({"cursor": {"size": 40}})"));
        QVERIFY(!config.fileTurnsWatchOn());
    }

    void aBadFileDoesNotEndATemporaryValue()
    {
        ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        QVERIFY(config.changeSetting(**findConfigKey(QStringLiteral("effects.blurRadiusPx")), 5, false));
        QVERIFY(file.save("{ not json"));
        QVERIFY(!config.reload());
        QCOMPARE(config.data().effects.blurRadiusPx, 5);
        QVERIFY(file.save("{}"));
        QVERIFY(config.reload());
        QVERIFY(config.data().effects.blurRadiusPx != 5);
    }

    void bindsWithoutTheDefaultsTurnThemOff()
    {
        ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        const std::size_t defaults = config.data().binds.size();
        QVERIFY(defaults > 1);
        const QJsonArray binds{QJsonObject{{QStringLiteral("combo"), QStringLiteral("Super+g")},
                                           {QStringLiteral("action"), QStringLiteral("zoom-in")}}};
        const ConfigKey& key = **findConfigKey(QStringLiteral("binds"));
        for (const bool persists : {false, true}) {
            QVERIFY(config.changeSetting(key, binds, persists));
            QCOMPARE(config.data().binds.size(), std::size_t{1});
            QVERIFY(!config.data().useDefaultBinds);
            QVERIFY(config.changeSetting(key, QJsonValue::Undefined, persists));
            QCOMPARE(config.data().binds.size(), defaults);
        }
        QVERIFY(QFile::exists(file.path));
    }

    void aSessionWithoutAFileSavesNothing()
    {
        ConfigFile file;
        PhosphorConfigManager config(file.path);
        config.setSkipFileLoad(true);
        QVERIFY(config.reload());
        const ConfigKey& key = **findConfigKey(QStringLiteral("cursor.size"));
        const auto saved = config.changeSetting(key, 48, true);
        QVERIFY(!saved);
        QCOMPARE(saved.error().kind, ConfigChangeError::Kind::NoFile);
        QVERIFY(config.changeSetting(key, 48, false));
        QCOMPARE(config.data().cursor.size, 48);
        QVERIFY(!QFile::exists(file.path));
    }

    void eachKeyRefusesAWrongValue()
    {
        QStringList seen;
        for (const ConfigKey& key : configKeys()) {
            const QString path(key.path);
            QVERIFY2(!seen.contains(path), qPrintable(path));
            seen.append(path);
            const QJsonValue wrong = key.type == ConfigKey::Type::Bool ? QJsonValue(1) : QJsonValue(true);
            const CheckedConfig checked = checkConfig(withValue(path, wrong), {});
            QCOMPARE(checked.mistakes.size(), 1);
            QCOMPARE(checked.mistakes.first().path, path);
            QVERIFY2(checked.mistakes.first().reason.startsWith(path + QStringLiteral(" must be ")), qPrintable(path));
        }
    }

    void eachKeyTakesItsLimitsAndWords()
    {
        for (const ConfigKey& key : configKeys()) {
            QJsonArray good;
            QJsonArray bad;
            if (key.type == ConfigKey::Type::Word) {
                for (const QString& word : QString(key.words).split(QStringLiteral(", "))) {
                    good.append(word);
                }
                bad.append(QStringLiteral("no such word"));
            } else if (key.type == ConfigKey::Type::WholeNumber || key.type == ConfigKey::Type::Number) {
                good = {key.min, key.max};
                bad = {key.min - 1, key.max + 1};
            }
            if (key.type == ConfigKey::Type::WholeNumber) {
                bad.append(key.min + 0.5);
            }
            for (const QJsonValue& value : std::as_const(good)) {
                QCOMPARE(wrongValueReason(key, value), QString());
            }
            for (const QJsonValue& value : std::as_const(bad)) {
                QVERIFY2(!wrongValueReason(key, value).isEmpty(), key.path.data());
            }
        }
    }

    void aWrongValueKeepsTheOneFromBefore()
    {
        const QJsonObject used = json(R"({"cursor": {"size": 32}, "input": {"mouse": {"accelSpeed": 0.5}}})");
        const CheckedConfig checked = checkConfig(
            json(R"({"cursor": {"size": 200, "hideWhenTyping": 1, "theme": "Breeze"}, "input": 5, "future": 1})"),
            used);
        QCOMPARE(reasons(checked),
                 (QStringList{QStringLiteral("input must be an object of settings"),
                              QStringLiteral("cursor.size must be a whole number from 16 to 96"),
                              QStringLiteral("cursor.hideWhenTyping must be true or false")}));
        QCOMPARE(checked.root,
                 json(R"({"cursor": {"size": 32, "theme": "Breeze"}, "input": {"mouse": {"accelSpeed": 0.5}},
                          "future": 1})"));
    }

    void aWrongEntryKeepsItsVersionFromBefore_data()
    {
        QTest::addColumn<QString>("path");
        QTest::addColumn<QByteArray>("good");
        QTest::addColumn<QByteArray>("wrong");
        QTest::addColumn<QByteArray>("other");
        QTest::addColumn<QString>("reason");
        QTest::newRow("binds") << QStringLiteral("binds") << QByteArray(R"({"combo": "Super+X", "action": "close"})")
                               << QByteArray(R"({"combo": "super+x", "action": "clos"})")
                               << QByteArray(R"({"combo": "Super+Y", "command": "a b"})")
                               << QStringLiteral("in the key binding \"super+x\", action is unknown");
        QTest::newRow("binds with an id")
            << QStringLiteral("binds") << QByteArray(R"({"id": "mine", "combo": "Super+X", "action": "close"})")
            << QByteArray(R"({"id": "mine", "combo": "Super+", "action": "close"})")
            << QByteArray(R"({"combo": "Super+Y", "command": ["a"]})")
            << QStringLiteral("in the key binding \"Super+\", combo is not a key combination");
        QTest::newRow("switches")
            << QStringLiteral("switches") << QByteArray(R"({"switch": "lid-close", "command": "a"})")
            << QByteArray(R"({"switch": "lid-close", "command": 5})")
            << QByteArray(R"({"switch": "lid-open", "command": "b"})")
            << QStringLiteral("in the switch binding \"lid-close\", command must be text or a list of texts");
        QTest::newRow("gestures") << QStringLiteral("gestures.bindings")
                                  << QByteArray(R"({"gesture": "swipe:3:left", "action": "close"})")
                                  << QByteArray(R"({"gesture": "swipe:3:left"})")
                                  << QByteArray(R"({"gesture": "swipe:3:right", "action": "close"})")
                                  << QStringLiteral(
                                         "in the gesture binding \"swipe:3:left\", action or command is missing");
        QTest::newRow("layerRules") << QStringLiteral("layerRules")
                                    << QByteArray(R"({"namespace": "bar", "hideInOverview": true})")
                                    << QByteArray(R"({"namespace": "bar", "hideInOverview": 1})")
                                    << QByteArray(R"({"namespace": "dock"})")
                                    << QStringLiteral(
                                           "in the layer rule \"bar\", hideInOverview must be true or false");
        QTest::newRow("outputs") << QStringLiteral("outputs") << QByteArray(R"({"name": "DP-1", "scale": 2})")
                                 << QByteArray(R"({"name": "DP-1", "scale": 20})")
                                 << QByteArray(R"({"name": "DP-2", "scale": 1})")
                                 << QStringLiteral("in the output \"DP-1\", scale must be a number from 0.1 to 16");
        QTest::newRow("displayProfiles") << QStringLiteral("displayProfiles")
                                         << QByteArray(R"({"name": "Home", "outputs": []})")
                                         << QByteArray(R"({"name": "Home", "outputs": 5})")
                                         << QByteArray(R"({"name": "Work"})")
                                         << QStringLiteral("in the display profile \"Home\", outputs must be a list");
        QTest::newRow("a gesture in another form")
            << QStringLiteral("gestures.bindings") << QByteArray(R"({"gesture": "pinch:2:in", "action": "close"})")
            << QByteArray(R"({"gesture": "pinch:2:inward", "action": "clos"})")
            << QByteArray(R"({"gesture": "pinch:2:out", "action": "close"})")
            << QStringLiteral("in the gesture binding \"pinch:2:inward\", action is unknown");
        QTest::newRow("a device with its vendor")
            << QStringLiteral("input.devices") << QByteArray(R"({"matchName": "Mouse", "accelSpeed": 0.5})")
            << QByteArray(R"({"matchName": "Mouse", "vendorId": 5, "accelSpeed": 3})")
            << QByteArray(R"({"vendorId": 5, "productId": 6})")
            << QStringLiteral("in the input device \"Mouse\", accelSpeed must be a number from -1 to 1");
        QTest::newRow("devices") << QStringLiteral("input.devices")
                                 << QByteArray(R"({"matchName": "Mouse", "accelSpeed": 0.5})")
                                 << QByteArray(R"({"matchName": "Mouse", "accelSpeed": 3})")
                                 << QByteArray(R"({"vendorId": 5, "productId": 6})")
                                 << QStringLiteral(
                                        "in the input device \"Mouse\", accelSpeed must be a number from -1 to 1");
    }

    void aWrongEntryKeepsItsVersionFromBefore()
    {
        QFETCH(const QString, path);
        QFETCH(const QByteArray, good);
        QFETCH(const QByteArray, wrong);
        QFETCH(const QByteArray, other);
        QFETCH(const QString, reason);
        const QJsonObject used = withValue(path, QJsonArray{json(good), json(other)});
        QCOMPARE(reasons(checkConfig(used, {})), QStringList());

        // The entry is at another place now.
        const QJsonObject root = withValue(path, QJsonArray{json(other), json(wrong)});
        const CheckedConfig kept = checkConfig(root, used);
        QCOMPARE(kept.mistakes,
                 (QList<ConfigMistake>{{path + QStringLiteral("[1]"), reason, ConfigMistake::Remedy::KeepsEntry}}));
        QCOMPARE(kept.root, withValue(path, QJsonArray{json(other), json(good)}));
        // The next check gives the same answer.
        QCOMPARE(checkConfig(root, kept.root).mistakes, kept.mistakes);

        const CheckedConfig leftOut = checkConfig(root, {});
        QCOMPARE(leftOut.mistakes,
                 (QList<ConfigMistake>{{path + QStringLiteral("[1]"), reason, ConfigMistake::Remedy::LeavesOut}}));
        QCOMPARE(leftOut.root, withValue(path, QJsonArray{json(other)}));
        QCOMPARE(checkConfig(root, leftOut.root).mistakes, leftOut.mistakes);
    }

    /// Two entries for the same switch are allowed, so the good one must not come back for the wrong one.
    void aGoodEntryDoesNotReplaceAWrongOne()
    {
        const CheckedConfig checked =
            checkConfig(json(R"({"switches": [{"switch": "lid-close", "command": "a"}, {"switch": "lid-close"}]})"),
                        json(R"({"switches": [{"switch": "lid-close", "command": "a"},
                                              {"switch": "lid-close", "command": "b"}]})"));
        QCOMPARE(checked.root, json(R"({"switches": [{"switch": "lid-close", "command": "a"},
                                                     {"switch": "lid-close", "command": "b"}]})"));
        QCOMPARE(checked.mistakes.size(), 1);
    }

    void eachWrongEntryHasItsOwnVersion_data()
    {
        QTest::addColumn<QString>("path");
        QTest::addColumn<QByteArray>("used");
        QTest::addColumn<QByteArray>("now");
        QTest::addColumn<QByteArray>("checked");
        const QString binds = QStringLiteral("binds");
        const QString switches = QStringLiteral("switches");
        const QString outputs = QStringLiteral("outputs");
        QTest::newRow("the id of another entry")
            << binds << QByteArray(R"([{"id": "a", "combo": "Super+X", "action": "close"}])")
            << QByteArray(R"([{"combo": "Super+X", "action": 5}, {"id": "a", "combo": "Super+Y", "action": "close"}])")
            << QByteArray(R"([{"id": "a", "combo": "Super+Y", "action": "close"}])");
        QTest::newRow("two wrong ones, one version")
            << switches << QByteArray(R"([{"switch": "lid-close", "command": "a"}])")
            << QByteArray(R"([{"switch": "lid-close", "command": 1}, {"switch": "lid-close", "command": 2}])")
            << QByteArray(R"([{"switch": "lid-close", "command": "a"}])");
        QTest::newRow("two wrong ones, two versions")
            << switches
            << QByteArray(R"([{"switch": "lid-close", "command": "a"}, {"switch": "lid-close", "command": "b"}])")
            << QByteArray(R"([{"switch": "lid-close", "command": 1}, {"switch": "lid-close", "command": 2}])")
            << QByteArray(R"([{"switch": "lid-close", "command": "a"}, {"switch": "lid-close", "command": "b"}])");
        QTest::newRow("a changed good one takes its version")
            << switches
            << QByteArray(R"([{"switch": "lid-close", "command": "a"}, {"switch": "lid-close", "command": "b"}])")
            << QByteArray(R"([{"switch": "lid-close", "command": "c"}, {"switch": "lid-close", "command": 2}])")
            << QByteArray(R"([{"switch": "lid-close", "command": "c"}, {"switch": "lid-close", "command": "b"}])");
        QTest::newRow("an output with more names") << outputs << QByteArray(R"([{"name": "DP-1", "scale": 2}])")
                                                   << QByteArray(R"([{"name": "DP-1", "make": "Dell", "scale": 20}])")
                                                   << QByteArray(R"([{"name": "DP-1", "scale": 2}])");
        QTest::newRow("an output that gets its connector")
            << outputs << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])")
            << QByteArray(R"([{"name": "DP-1", "make": "Dell", "model": "U27", "scale": 20}])")
            << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])");
        QTest::newRow("the entry with the most names")
            << outputs << QByteArray(R"([{"make": "Dell", "scale": 1}, {"make": "Dell", "model": "U27", "scale": 2}])")
            << QByteArray(R"([{"name": "DP-1", "make": "Dell", "model": "U27", "scale": 20}])")
            << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])");
        QTest::newRow("a wrong name says nothing")
            << outputs << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])")
            << QByteArray(R"([{"make": "Dell", "model": 5}])")
            << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])");
        QTest::newRow("a wrong name of another type says nothing")
            << outputs << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}, {"make": "Dell", "scale": 1}])")
            << QByteArray(R"([{"make": "Dell", "model": null}, {"make": "Dell", "scale": 3}])")
            << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}, {"make": "Dell", "scale": 3}])");
        QTest::newRow("a general entry before the one with the most names")
            << outputs << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])")
            << QByteArray(R"([{"make": "Dell", "scale": 1},
                              {"name": "DP-1", "make": "Dell", "model": "U27", "scale": 20}])")
            << QByteArray(R"([{"make": "Dell", "scale": 1}, {"make": "Dell", "model": "U27", "scale": 2}])");
        QTest::newRow("names that differ in the case")
            << QStringLiteral("displayProfiles") << QByteArray(R"([{"name": "Home", "outputs": [{"name": "DP-1"}]},
                              {"name": "home", "outputs": [{"name": "DP-2"}]}])")
            << QByteArray(R"([{"name": "home", "outputs": 5}, {"name": "Home", "outputs": []}])")
            << QByteArray(R"([{"name": "home", "outputs": [{"name": "DP-2"}]}, {"name": "Home", "outputs": []}])");
        QTest::newRow("another model of the same make")
            << outputs << QByteArray(R"([{"make": "Dell", "model": "U27", "scale": 2}])")
            << QByteArray(R"([{"make": "Dell", "model": "U32", "scale": 20}])") << QByteArray("[]");
        QTest::newRow("the ID and the trigger")
            << binds << QByteArray(R"([{"id": "m", "combo": "Super+Y", "action": "close"},
                              {"id": "m", "combo": "Super+X", "action": "lock"}])")
            << QByteArray(R"([{"id": "m", "combo": "Super+X", "action": "bad"}])")
            << QByteArray(R"([{"id": "m", "combo": "Super+X", "action": "lock"}])");
        QTest::newRow("a switch in another form")
            << switches << QByteArray(R"([{"switch": "lid-close", "command": "a"}])")
            << QByteArray(R"([{"switch": "lid_close", "command": 5}])")
            << QByteArray(R"([{"switch": "lid-close", "command": "a"}])");
        QTest::newRow("two monitors at one connector")
            << outputs
            << QByteArray(
                   R"([{"name": "DP-1", "make": "LG", "scale": 1}, {"name": "DP-1", "make": "Dell", "scale": 2}])")
            << QByteArray(R"([{"name": "DP-1", "make": "Dell", "scale": 20}])")
            << QByteArray(R"([{"name": "DP-1", "make": "Dell", "scale": 2}])");
    }

    void eachWrongEntryHasItsOwnVersion()
    {
        QFETCH(const QString, path);
        QFETCH(const QByteArray, used);
        QFETCH(const QByteArray, now);
        QFETCH(const QByteArray, checked);
        const auto list = [&path](const QByteArray& entries) {
            return QJsonObject{{path, QJsonDocument::fromJson(entries).array()}};
        };
        const CheckedConfig first = checkConfig(list(now), list(used));
        QCOMPARE(first.root, list(checked));
        // The notice can check the file before and after the reload, and says the same each time.
        const CheckedConfig second = checkConfig(list(now), first.root);
        QCOMPARE(second.root, first.root);
        QCOMPARE(second.mistakes, first.mistakes);
    }

    void aDisabledBindNeedsNoGoodAction()
    {
        const QJsonObject root =
            json(R"({"binds": [{"combo": "Super+X", "disabled": true, "action": "no such one", "command": 5}]})");
        const CheckedConfig checked = checkConfig(root, {});
        QCOMPARE(reasons(checked), QStringList());
        QCOMPARE(checked.root, root);
    }

    void eachVariableOfTheEnvironmentCountsAlone()
    {
        for (const QString& path : {QStringLiteral("startup.environment"), QStringLiteral("startup.env")}) {
            const QJsonObject used =
                json(R"({"startup": {"environment": {"A": "1", "GONE": "2", "LD_PRELOAD": "y"}}})");
            const CheckedConfig checked =
                checkConfig(withValue(path, json(R"({"A": 5, "B": "b", "C": 6, "LD_PRELOAD": "x"})")), used);
            QCOMPARE(checked.root, withValue(path, json(R"({"A": "1", "B": "b"})")));
            const auto leavesOut = ConfigMistake::Remedy::LeavesOut;
            QCOMPARE(checked.mistakes,
                     (QList<ConfigMistake>{
                         {path + QStringLiteral(".A"),
                          QStringLiteral("in the environment variable \"A\", the value must be text"),
                          ConfigMistake::Remedy::KeepsEntry},
                         {path + QStringLiteral(".C"),
                          QStringLiteral("in the environment variable \"C\", the value must be text"), leavesOut},
                         {path + QStringLiteral(".LD_PRELOAD"),
                          QStringLiteral("in the environment variable \"LD_PRELOAD\", the name is not allowed"),
                          leavesOut}}));
        }
    }

    void aVariableWithSpacesIsTheSameOne()
    {
        const auto variables = [](const QByteArray& object) {
            return withValue(QStringLiteral("startup.environment"), json(object));
        };
        // The good one in the file counts.
        QCOMPARE(checkConfig(variables(R"({"A": "1", "A ": 5})"), variables(R"({"A": "0"})")).root,
                 variables(R"({"A": "1"})"));
        // The last one counted before.
        QCOMPARE(checkConfig(variables(R"({"A": 5})"), variables(R"({"A": "0", "A ": "1"})")).root,
                 variables(R"({"A": "1"})"));
    }

    /// A good value in another spelling counts at once, and again after each later change of it.
    void aGoodValueInAnotherSpellingCounts_data()
    {
        QTest::addColumn<QByteArray>("first");
        QTest::addColumn<QByteArray>("second");
        QTest::addColumn<QByteArray>("checked");
        QTest::newRow("setting")
            << QByteArray(R"({"privacy": {"screencastBlockAppIds": 5, "blockOutFromScreencast": ["a"]}})")
            << QByteArray(R"({"privacy": {"screencastBlockAppIds": 5, "blockOutFromScreencast": ["a", "secret"]}})")
            << QByteArray(R"({"privacy": {"blockOutFromScreencast": ["a", "secret"]}})");
        QTest::newRow("section") << QByteArray(R"({"gestures": {"hotCorners": 5, "topRight": "close"}})")
                                 << QByteArray(R"({"gestures": {"hotCorners": 5, "topRight": "lock"}})")
                                 << QByteArray(
                                        R"({"gestures": {"topRight": "lock", "hotCorners": {"topRight": "lock"}}})");
    }

    void aGoodValueInAnotherSpellingCounts()
    {
        QFETCH(const QByteArray, first);
        QFETCH(const QByteArray, second);
        QFETCH(const QByteArray, checked);
        const CheckedConfig result = checkConfig(json(second), checkConfig(json(first), {}).root);
        QCOMPARE(result.root, json(checked));
        QCOMPARE(result.mistakes.size(), 1);
        QCOMPARE(checkConfig(json(second), {}).root, result.root);
    }

    /// The defaults replace the result of the last load when the file is away. A file that cannot be read does not.
    void aFileThatIsAwayEndsTheResultOfTheLastLoad()
    {
        const ConfigFile file;
        PhosphorConfigManager config(file.path);
        const QByteArray wrong = R"({"cursor": {"size": 200}})";
        const auto size = [&config, &wrong] {
            return config.check(json(wrong))
                .root.value(QStringLiteral("cursor"))
                .toObject()
                .value(QStringLiteral("size"));
        };
        QVERIFY(file.save(R"({"cursor": {"size": 32}})"));
        QVERIFY(config.reload());
        QVERIFY(file.save(wrong));
        QVERIFY(config.reload());
        QVERIFY(file.save("{"));
        QVERIFY(!config.reload());
        QCOMPARE(size(), QJsonValue(32));
        QVERIFY(QFile::remove(file.path));
        QVERIFY(config.reload());
        QCOMPARE(size(), QJsonValue(QJsonValue::Undefined));
    }

    void aWrongValueFindsTheOtherSpelling_data()
    {
        QTest::addColumn<QByteArray>("used");
        QTest::addColumn<QByteArray>("now");
        QTest::addColumn<QByteArray>("checked");
        QTest::newRow("startup") << QByteArray(R"({"startup": {"exec_once": ["a"]}})")
                                 << QByteArray(R"({"startup": {"execOnce": 5}})")
                                 << QByteArray(R"({"startup": {"execOnce": ["a"]}})");
        QTest::newRow("hidden by another spelling")
            << QByteArray(R"({"gestures": {"topLeft": "lock"}})")
            << QByteArray(R"({"gestures": {"hotCorners": {"topRight": "close"}, "topLeft": 5}})")
            << QByteArray(R"({"gestures": {"hotCorners": {"topRight": "close"}}})");
        QTest::newRow("privacy") << QByteArray(R"({"privacy": {"screencastBlockAppIds": ["a"]}})")
                                 << QByteArray(R"({"privacy": {"blockOutFromScreencast": 5}})")
                                 << QByteArray(R"({"privacy": {"blockOutFromScreencast": ["a"]}})");
        QTest::newRow("corner") << QByteArray(R"({"gestures": {"topLeft": "lock"}})")
                                << QByteArray(R"({"gestures": {"hotCorners": {"topLeft": 5}}})")
                                << QByteArray(R"({"gestures": {"hotCorners": {"topLeft": "lock"}}})");
        QTest::newRow("section") << QByteArray(R"({"gestures": {"topLeft": "lock"}})")
                                 << QByteArray(R"({"gestures": {"hotCorners": 5}})")
                                 << QByteArray(R"({"gestures": {"hotCorners": {"topLeft": "lock"}}})");
        QTest::newRow("section beside a flat corner")
            << QByteArray(R"({"gestures": {"topLeft": "lock"}})")
            << QByteArray(R"({"gestures": {"hotCorners": 5, "topRight": "close"}})")
            << QByteArray(R"({"gestures": {"topRight": "close", "hotCorners": {"topLeft": "lock",
                                                                               "topRight": "close"}}})");
        QTest::newRow("name with a space") << QByteArray(R"({"startup": {"environment": {"A": "1"}}})")
                                           << QByteArray(R"({"startup": {"environment": {" A": 5}}})")
                                           << QByteArray(R"({"startup": {"environment": {" A": "1"}}})");
        // The flat key had no effect, because the object was there.
        QTest::newRow("spelling without effect")
            << QByteArray(R"({"gestures": {"topLeft": "lock", "hotCorners": {"topRight": "close"}}})")
            << QByteArray(R"({"gestures": {"hotCorners": {"topLeft": 5}}})")
            << QByteArray(R"({"gestures": {"hotCorners": {}}})");
    }

    void aWrongValueFindsTheOtherSpelling()
    {
        QFETCH(const QByteArray, used);
        QFETCH(const QByteArray, now);
        QFETCH(const QByteArray, checked);
        const CheckedConfig result = checkConfig(json(now), json(used));
        QCOMPARE(result.root, json(checked));
        QCOMPARE(result.mistakes.size(), 1);
        QCOMPARE(checkConfig(json(now), result.root).root, result.root);
    }

    /// The notice checks the file before or after the reload, and a program can reload the same file again. A second
    /// check of these files against the first result would give another one.
    void theSameFileGivesTheSameResult_data()
    {
        QTest::addColumn<QByteArray>("used");
        QTest::addColumn<QByteArray>("now");
        QTest::newRow("two bindings with one id")
            << QByteArray(R"({"binds": [{"id": "m", "combo": "Super+Y", "action": "close"},
                                        {"id": "m", "combo": "Super+X", "action": "lock"}]})")
            << QByteArray(R"({"binds": [{"combo": "Super+X", "action": "bad"},
                                        {"id": "m", "combo": "Super+Y", "action": "bad"}]})");
        QTest::newRow("two outputs with one name")
            << QByteArray(R"({"outputs": [{"name": "DP-1", "scale": 2}, {"name": "DP-1", "scale": 1}]})")
            << QByteArray(R"({"outputs": [{"name": "DP-1", "make": "Dell", "scale": 20},
                                          {"name": "DP-1", "scale": 20}]})");
        QTest::newRow("both spellings") << QByteArray(R"({"startup": {"env": {"B": "old"}}})")
                                        << QByteArray(R"({"startup": {"environment": {"A": "1"}, "env": {"B": 5}}})");
        QTest::newRow("two profiles with one name")
            << QByteArray("{}") << QByteArray(R"({"displayProfiles": [{"name": "Home", "outputs": 5},
                                                  {"name": "Home", "outputs": [{"name": "DP-2"}, 7]}]})");
        QTest::newRow("a list in two spellings")
            << QByteArray("{}") << QByteArray(R"({"startup": {"execOnce": 5, "exec_once": ["b"]}})");
    }

    void theSameFileGivesTheSameResult()
    {
        QFETCH(const QByteArray, used);
        QFETCH(const QByteArray, now);
        const ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(file.save(used));
        QVERIFY(config.reload());
        const CheckedConfig before = config.check(json(now));
        QVERIFY(!before.mistakes.isEmpty());
        QVERIFY(file.save(now));
        QJsonObject root;
        for (int i = 0; i < 3; ++i) {
            QVERIFY(config.reload());
            const CheckedConfig after = config.check(json(now));
            QCOMPARE(after.mistakes, before.mistakes);
            if (i > 0) {
                QCOMPARE(after.root, root);
            }
            root = after.root;
        }
        root.remove(QStringLiteral("useDefaultBinds"));
        QJsonObject first = before.root;
        first.remove(QStringLiteral("useDefaultBinds"));
        QCOMPARE(root, first);
    }

    void aWrongUseDefaultBindsKeepsTheBinds()
    {
        const ConfigFile file;
        PhosphorConfigManager config(file.path);
        // With no file, the default key bindings count.
        QVERIFY(config.reload());
        QVERIFY(config.data().useDefaultBinds);
        const QByteArray wrong = R"({"useDefaultBinds": 5, "binds": [{"combo": "Super+X", "action": "close"}]})";
        QVERIFY(file.save(wrong));
        for (int i = 0; i < 2; ++i) {
            QVERIFY(config.reload());
            QVERIFY(config.data().useDefaultBinds);
        }
        QVERIFY(file.save(R"({"binds": []})"));
        QVERIFY(config.reload());
        QVERIFY(!config.data().useDefaultBinds);
        QVERIFY(file.save(R"({"useDefaultBinds": 5})"));
        QVERIFY(config.reload());
        QVERIFY(!config.data().useDefaultBinds);
    }

    void aWrongOutputOfAProfileKeepsItsVersion()
    {
        const QJsonObject used =
            json(R"({"displayProfiles": [{"name": "Home", "outputs": [{"name": "DP-1", "scale": 2}]}]})");
        const CheckedConfig checked = checkConfig(
            json(R"({"displayProfiles": [{"name": "Home", "outputs": [{"name": "DP-2"}, {"name": "DP-1", "x": "a"},
                     7]}]})"),
            used);
        QCOMPARE(reasons(checked),
                 (QStringList{
                     QStringLiteral("in the output \"DP-1\" of the display profile \"Home\", x must be a whole number "
                                    "from -65536 to 65536"),
                     QStringLiteral("in the output 3 of the display profile \"Home\", the entry must be an object of "
                                    "settings")}));
        QCOMPARE(checked.root, json(R"({"displayProfiles": [{"name": "Home", "outputs": [{"name": "DP-2"},
                                        {"name": "DP-1", "scale": 2}]}]})"));
    }

    void unknownKeysAreNamed()
    {
        QCOMPARE(
            unknownConfigKeys(json(R"({"cursor": {"size": 24, "colour": 1}, "later": 1,
                     "decorations": {"packParameters": {"any": 1}}, "outputs": [{"name": "a", "zoom": 1}]})")),
            (QStringList{QStringLiteral("cursor.colour"), QStringLiteral("later"), QStringLiteral("outputs[0].zoom")}));
    }

    void theSchemaHasEachKey()
    {
        const QVariantMap root = PhosphorConfigManager::configSchema();
        const auto below = [](QVariantMap schema, const QString& path) {
            for (const QString& name : path.split(u'.')) {
                schema = schema.value(QStringLiteral("properties")).toMap().value(name).toMap();
            }
            return schema;
        };
        for (const ConfigKey& key : configKeys()) {
            QVERIFY2(!below(root, key.path).isEmpty(), key.path.data());
        }
        const QVariantMap size = below(root, QStringLiteral("cursor.size"));
        QCOMPARE(size.value(QStringLiteral("type")).toString(), QStringLiteral("integer"));
        QCOMPARE(size.value(QStringLiteral("minimum")).toInt(), 16);
        QCOMPARE(below(root, QStringLiteral("input.mouse.accelProfile")).value(QStringLiteral("enum")).toStringList(),
                 (QStringList{QStringLiteral("adaptive"), QStringLiteral("flat")}));
        const QVariantMap output = below(root, QStringLiteral("outputs")).value(QStringLiteral("items")).toMap();
        QCOMPARE(below(output, QStringLiteral("scale")).value(QStringLiteral("type")).toString(),
                 QStringLiteral("number"));
        QVERIFY(!below(root, QStringLiteral("gestures.bindings")).value(QStringLiteral("items")).toMap().isEmpty());
        const QVariantMap transform = below(output, QStringLiteral("transform"));
        QVERIFY(transform.value(QStringLiteral("enum")).toList().contains(QStringLiteral("flipped-90")));
        QVERIFY(transform.value(QStringLiteral("enum")).toList().contains(7));
        QCOMPARE(below(root, QStringLiteral("plugins.paths")).value(QStringLiteral("type")).toString(),
                 QStringLiteral("array"));
        QCOMPARE(below(root, QStringLiteral("startup.environment")).value(QStringLiteral("type")).toString(),
                 QStringLiteral("object"));
        for (const QVariant& section : root.value(QStringLiteral("properties")).toMap()) {
            QVERIFY(section.toMap().contains(QStringLiteral("description")));
        }
    }

    void aFractionIsNoTransform()
    {
        std::int32_t transform = 0;
        QVERIFY(parseOutputTransformValue(1, transform));
        QCOMPARE(transform, 1);
        QVERIFY(parseOutputTransformValue(QStringLiteral("270"), transform));
        QCOMPARE(transform, 3);
        for (const QJsonValue& wrong :
             {QJsonValue(1.4), QJsonValue(-0.4), QJsonValue(7.4), QJsonValue(8), QJsonValue(QStringLiteral("1.4"))}) {
            QVERIFY(!parseOutputTransformValue(wrong, transform));
        }
        QCOMPARE(transform, 3);
        const CheckedConfig checked = checkConfig(json(R"({"outputs": [{"name": "DP-1", "transform": 1.4}]})"), {});
        QCOMPARE(checked.mistakes.size(), 1);
        QVERIFY(checked.root.value(QLatin1StringView("outputs")).toArray().isEmpty());
    }

    void aReloadKeepsTheValuesFromBefore()
    {
        const ConfigFile file;
        PhosphorConfigManager config(file.path);
        QVERIFY(file.save(R"({"cursor": {"size": 200}, "render": {"vfrIdle": true}})"));
        QVERIFY(config.reload());
        QCOMPARE(config.data().cursor.size, PhosphorConfigData{}.cursor.size);
        QVERIFY(config.data().render.vfrIdle);
        QVERIFY(file.save(R"({"cursor": {"size": 32}, "outputs": [{"name": "DP-1", "scale": 2}]})"));
        QVERIFY(config.reload());
        QVERIFY(file.save(R"({"cursor": {"size": "big"}, "outputs": [{"name": "DP-1", "scale": 99}]})"));
        QVERIFY(config.reload());
        QCOMPARE(config.data().cursor.size, 32);
        QCOMPARE(config.data().outputs.size(), 1U);
        QCOMPARE(config.data().outputs.front().scale, std::optional<double>(2));
        // Without the key, the default counts again.
        QVERIFY(file.save("{}"));
        QVERIFY(config.reload());
        QCOMPARE(config.data().cursor.size, PhosphorConfigData{}.cursor.size);
        QVERIFY(file.save("{\"cursor\": {\n\"size\": 32\n\"theme\": \"a\"}}"));
        QVERIFY(!config.reload());
        QVERIFY2(config.lastError().contains(QStringLiteral("line ")), qPrintable(config.lastError()));
    }

    void eachFaultySaveIsTold()
    {
        const ConfigFile file;
        QVERIFY(file.save(R"({"cursor": {"size": 200}})"));
        PhosphorConfigManager config(file.path);
        QVERIFY(config.reload());
        ConfigFileNotice notice(file.path, [&config](const QJsonObject& content) {
            return config.check(content);
        });
        QSignalSpy told(&notice, &ConfigFileNotice::mistakeFound);
        const auto texts = [&told] {
            QStringList all;
            for (const QList<QVariant>& call : std::as_const(told)) {
                all.append(call.constFirst().toString());
            }
            told.clear();
            return all;
        };
        notice.start();
        QTRY_COMPARE(told.count(), 1);
        QCOMPARE(texts(),
                 QStringList{QStringLiteral(
                     "config.json: cursor.size must be a whole number from 16 to 96. Using the default.")});
        // Each save, also with the same mistake.
        for (int columns = 0; columns < 2; ++columns) {
            QVERIFY(file.save(QByteArray(R"({"cursor": {"size": 200}, "note": )") + QByteArray::number(columns) + "}"));
            QTRY_COMPARE(told.count(), 1);
            QCOMPARE(texts(),
                     QStringList{QStringLiteral(
                         "config.json: cursor.size must be a whole number from 16 to 96. Keeping the current value.")});
        }
        // What stays and what is left out have a message each.
        QVERIFY(file.save(R"({"cursor": {"size": 200}, "binds": [{"combo": "Super+X", "action": "clos"}]})"));
        QTRY_COMPARE(told.count(), 2);
        QCOMPARE(
            texts(),
            (QStringList{
                QStringLiteral(
                    "config.json: cursor.size must be a whole number from 16 to 96. Keeping the current value."),
                QStringLiteral("config.json: in the key binding \"Super+X\", action is unknown. Leaving it out.")}));

        // While the session is locked, a mistake waits. One that is gone at the end is never told.
        notice.setHeld(true);
        QVERIFY(file.save("{"));
        QTest::qWait(1500);
        QVERIFY(file.save("{}"));
        notice.setHeld(false);
        QTest::qWait(300);
        QCOMPARE(texts(), QStringList());
        notice.setHeld(true);
        QVERIFY(file.save("{\n\"cursor\": {}\n\"input\": {}}"));
        QTest::qWait(300);
        QCOMPARE(texts(), QStringList());
        notice.setHeld(false);
        QTRY_COMPARE(told.count(), 1);
        const QString syntax = texts().first();
        QVERIFY2(syntax.startsWith(QStringLiteral("config.json, line "))
                     && syntax.endsWith(QStringLiteral(". Keeping the current settings.")),
                 qPrintable(syntax));

        // Without configWatchReload, only a reload looks at the file.
        notice.setFollowing(false);
        QVERIFY(file.save(R"({"cursor": {"size": 200}})"));
        QTest::qWait(300);
        QCOMPARE(texts(), QStringList());
        notice.checkOnce();
        QTRY_COMPARE(told.count(), 1);
        QVERIFY(file.save(R"({"cursor": {"size": 300}})"));
        QTest::qWait(300);
        QCOMPARE(told.count(), 1);
    }

    void theSaveThatEndsTheFollowingIsToldOnce()
    {
        const ConfigFile file;
        QVERIFY(file.save("{}"));
        ConfigFileNotice notice(file.path, [](const QJsonObject& content) {
            return checkConfig(content, {});
        });
        QSignalSpy told(&notice, &ConfigFileNotice::mistakeFound);
        notice.start();
        QTest::qWait(300);
        QVERIFY(file.save(R"({"configWatchReload": false, "cursor": {"size": 200}})"));
        QTRY_COMPARE(told.count(), 1);
        // The reload comes after that.
        notice.setFollowing(false);
        notice.checkOnce();
        QTest::qWait(300);
        QCOMPARE(told.count(), 1);
        // The next reload tells it again.
        notice.checkOnce();
        QTRY_COMPARE(told.count(), 2);

        // Here the reload comes first.
        notice.setFollowing(true);
        QVERIFY(file.save("{}"));
        QTest::qWait(300);
        QVERIFY(file.save(R"({"configWatchReload": false, "cursor": {"size": 300}})"));
        notice.setFollowing(false);
        notice.checkOnce();
        QTRY_COMPARE(told.count(), 3);
        QTest::qWait(300);
        QCOMPARE(told.count(), 3);
    }

    /// The file was away or had a syntax mistake since then, so its mistake is told again.
    void aMistakeThatComesBackIsTold_data()
    {
        QTest::addColumn<bool>("isRemoved");
        QTest::newRow("syntax mistake") << false;
        QTest::newRow("removed file") << true;
    }

    void aMistakeThatComesBackIsTold()
    {
        QFETCH(const bool, isRemoved);
        const ConfigFile file;
        QVERIFY(file.save("{}"));
        ConfigFileNotice notice(file.path, [](const QJsonObject& content) {
            return checkConfig(content, {});
        });
        QSignalSpy told(&notice, &ConfigFileNotice::mistakeFound);
        notice.start();
        QTest::qWait(300);
        const QByteArray wrong = R"({"cursor": {"size": 200}})";
        QVERIFY(file.save(wrong));
        QTRY_COMPARE(told.count(), 1);
        QVERIFY(isRemoved ? QFile::remove(file.path) : file.save("{"));
        if (isRemoved) {
            // The watcher waits before it takes the file as removed.
            QTest::qWait(3000);
        } else {
            QTRY_COMPARE(told.count(), 2);
        }
        const auto before = told.count();
        notice.setFollowing(false);
        QVERIFY(file.save(wrong));
        notice.checkOnce();
        QTRY_COMPARE(told.count(), before + 1);
    }

    /// Phosphor starts with a file that it cannot read, and does not follow it.
    void aFileThatCannotBeReadAtTheStartIsTold()
    {
        const ConfigFile file;
        QVERIFY(file.save(QByteArray()));
        ConfigFileNotice notice(file.path, [](const QJsonObject& content) {
            return checkConfig(content, {});
        });
        QSignalSpy told(&notice, &ConfigFileNotice::mistakeFound);
        notice.setFollowing(false);
        notice.start();
        QTRY_COMPARE(told.count(), 1);
        const QString text = told.first().constFirst().toString();
        QVERIFY2(text.startsWith(QStringLiteral("config.json: "))
                     && text.endsWith(QStringLiteral(". Using the defaults.")),
                 qPrintable(text));
    }
};

QTEST_GUILESS_MAIN(TestConfigMistakes)

#include "test_config_mistakes.moc"

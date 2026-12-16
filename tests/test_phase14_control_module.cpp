// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <aboutpagecontroller.h>
#include <bindspagecontroller.h>
#include <decorationspagecontroller.h>
#include <effectspagecontroller.h>
#include <inputpagecontroller.h>
#include <outputspagecontroller.h>
#include <phosphorconfigstore.h>
#include <phosphoripcbridge.h>

#include <backend/HeadlessBackend.h>
#include <config/PhosphorConfig.h>
#include <core/Compositor.h>
#include <ipc/BindsIpcTarget.h>
#include <ipc/ConfigIpcTarget.h>
#include <ipc/EffectsIpcTarget.h>
#include <ipc/OutputsIpcTarget.h>

#include <PhosphorIpc/IpcRouter.h>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>

#include <atomic>

using namespace Phosphor;
using namespace Phosphor::ControlModule;

class TestPhase14ControlModule final : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testConfigStorePreservesUnrelatedSections()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));

        // Seed config with an unrelated xwayland section.
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QJsonObject root;
            root.insert(QStringLiteral("xwayland"), QJsonObject{{QStringLiteral("enabled"), false}});
            f.write(QJsonDocument(root).toJson());
        }

        PhosphorConfigStore store(cfgPath, nullptr);
        QString err;
        QVERIFY(store.writeSectionObject(QStringLiteral("input"),
                                         QJsonObject{{QStringLiteral("focusPolicy"), QStringLiteral("sloppy")}}, err));
        QVERIFY(err.isEmpty());

        QJsonObject root;
        QVERIFY(store.readRoot(root, err));
        QCOMPARE(root.value(QLatin1String("xwayland")).toObject().value(QLatin1String("enabled")).toBool(true), false);
        QCOMPARE(root.value(QLatin1String("input")).toObject().value(QLatin1String("focusPolicy")).toString(),
                 QStringLiteral("sloppy"));
    }

    void testConfigStoreRefusesWriteOnCorruptJson()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        const QByteArray broken = "{ not valid json";
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(broken);
        }

        PhosphorConfigStore store(cfgPath, nullptr);
        QJsonObject root;
        QString err;
        QVERIFY(!store.readRoot(root, err));
        QVERIFY(!err.isEmpty());

        QVERIFY(!store.writeSectionObject(QStringLiteral("input"),
                                          QJsonObject{{QStringLiteral("focusPolicy"), QStringLiteral("click")}}, err));

        // Controller apply and discard must both fail cleanly without overwriting the file.
        InputPageController input(QStringLiteral("phosphor:input"), &store);
        input.setFocusPolicy(QStringLiteral("sloppy"));
        QSignalSpy applySpy(&input, &InputPageController::applyResult);
        input.apply();
        QCOMPARE(applySpy.count(), 1);
        QCOMPARE(applySpy.first().first().toBool(), false);
        QVERIFY(!applySpy.first().at(1).toString().isEmpty());

        QSignalSpy discardSpy(&input, &InputPageController::discardResult);
        input.discard();
        QCOMPARE(discardSpy.count(), 1);
        QCOMPARE(discardSpy.first().first().toBool(), false);

        QFile f(cfgPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), broken);
    }

    void testPageControllersStageApplyDiscardReset()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        PhosphorConfigStore store(cfgPath, nullptr);

        // Outputs defaults & bounds match compositor ColorState / OutputsIpcTarget.
        OutputsPageController outputs(QStringLiteral("phosphor:outputs"), &store, nullptr);
        QCOMPARE(outputs.sdrBrightnessNits(), 200.0);
        QCOMPARE(outputs.minSdrBrightnessNits(), 80);
        QCOMPARE(outputs.maxSdrBrightnessNits(), 600);
        outputs.setSdrBrightnessNits(10.0);
        QCOMPARE(outputs.sdrBrightnessNits(), 80.0);
        outputs.setSdrBrightnessNits(900.0);
        QCOMPARE(outputs.sdrBrightnessNits(), 600.0);

        // Input page controller defaults & focus-policy alias normalization.
        InputPageController input(QStringLiteral("phosphor:input"), &store);
        QVERIFY(!input.isDirty());
        QVERIFY(input.supportsReset());
        QCOMPARE(input.xkbLayout(), QStringLiteral("us"));
        input.setFocusPolicy(QStringLiteral("follow_mouse"));
        QCOMPARE(input.focusPolicy(), QStringLiteral("follow-mouse"));
        input.setRepeatRate(40);
        input.setRepeatDelayMs(300);
        input.setXkbLayout(QStringLiteral("de"));
        QVERIFY(input.isDirty());

        QSignalSpy inputApplySpy(&input, &InputPageController::applyResult);
        input.apply();
        QCOMPARE(inputApplySpy.count(), 1);
        QCOMPARE(inputApplySpy.first().first().toBool(), true);
        QVERIFY(!input.isDirty());

        // Reload in PhosphorConfigManager to verify schema compatibility.
        PhosphorConfigManager mgr(cfgPath);
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().focusPolicy, FocusPolicy::FollowMouse);
        QCOMPARE(mgr.data().keyboard.repeatRate, 40);
        QCOMPARE(mgr.data().keyboard.repeatDelayMs, 300);
        QCOMPARE(QString::fromStdString(mgr.data().keyboard.layout), QStringLiteral("de"));

        // Discard restores saved state.
        input.setFocusPolicy(QStringLiteral("click"));
        QVERIFY(input.isDirty());
        QSignalSpy inputDiscardSpy(&input, &InputPageController::discardResult);
        input.discard();
        QCOMPARE(inputDiscardSpy.count(), 1);
        QCOMPARE(inputDiscardSpy.first().first().toBool(), true);
        QVERIFY(!input.isDirty());
        QCOMPARE(input.focusPolicy(), QStringLiteral("follow-mouse"));

        // Reset stages factory defaults.
        input.resetToDefaults();
        QVERIFY(input.isDirty());
        QCOMPARE(input.focusPolicy(), QStringLiteral("click"));
        QCOMPARE(input.xkbLayout(), QStringLiteral("us"));
        QCOMPARE(input.repeatRate(), 25);

        // Decorations page controller defaults, modes, and cornerRadii override handling.
        DecorationsPageController deco(QStringLiteral("phosphor:decorations"), &store);
        QVERIFY(!deco.isDirty());
        QCOMPARE(deco.decorationMode(), QStringLiteral("server"));
        QCOMPARE(deco.titleBarHeight(), 42);
        QCOMPARE(deco.cornerRadius(), 14);
        QCOMPARE(deco.shadowEnabled(), false);

        deco.setDecorationMode(QStringLiteral("client-side"));
        QCOMPARE(deco.decorationMode(), QStringLiteral("client"));
        deco.setDecorationMode(QStringLiteral("auto"));
        QCOMPARE(deco.decorationMode(), QStringLiteral("auto"));
        deco.setDecorationMode(QStringLiteral("client"));
        deco.setTitleBarHeight(36);
        deco.setBorderWidth(4);
        deco.setCornerRadius(10);
        deco.setShadowEnabled(true);
        deco.setBorderPack(QStringLiteral("border-rgb"));
        QVERIFY(deco.isDirty());
        QSignalSpy decoApplySpy(&deco, &DecorationsPageController::applyResult);
        deco.apply();
        QCOMPARE(decoApplySpy.count(), 1);
        QCOMPARE(decoApplySpy.first().first().toBool(), true);
        QVERIFY(!deco.isDirty());

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().decorationMode, DecorationMode::ClientSide);
        QCOMPARE(mgr.data().decorationStyle.titleBarHeight, 36);
        QCOMPARE(mgr.data().decorationStyle.borderWidth, 4);
        QCOMPARE(mgr.data().decorationStyle.cornerRadii[0], std::uint16_t{10});
        QCOMPARE(mgr.data().decorationStyle.shadowEnabled, true);
        QCOMPARE(mgr.data().borderPackId, QStringLiteral("border-rgb"));

        // Per-corner cornerRadii in config.json is read and cleared once cornerRadius is edited.
        {
            QJsonObject decObj;
            QString err;
            QVERIFY(store.readSectionObject(QStringLiteral("decorations"), decObj, err));
            decObj.insert(QLatin1String("cornerRadii"), QJsonArray{20, 20, 20, 20});
            QVERIFY(store.writeSectionObject(QStringLiteral("decorations"), decObj, err));
        }
        DecorationsPageController decoRadii(QStringLiteral("phosphor:decorations"), &store);
        QCOMPARE(decoRadii.cornerRadius(), 20);
        decoRadii.setCornerRadius(8);
        decoRadii.apply();
        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().decorationStyle.cornerRadii[0], std::uint16_t{8});

        // Binds page controller validation, quoted args, unique IDs, and extra-key preservation.
        {
            QString err;
            QJsonObject existingBind;
            existingBind.insert(QLatin1String("id"), QStringLiteral("bind-1"));
            existingBind.insert(QLatin1String("combo"), QStringLiteral("Super+Return"));
            existingBind.insert(QLatin1String("command"),
                                QJsonArray{QStringLiteral("afterglow"), QStringLiteral("--title"),
                                           QStringLiteral("my \"terminal\""), QStringLiteral("a\\b")});
            existingBind.insert(QLatin1String("customMeta"), QStringLiteral("keep-me"));
            QVERIFY(store.writeSectionArray(QStringLiteral("binds"), QJsonArray{existingBind}, err));
        }

        BindsPageController binds(QStringLiteral("phosphor:binds"), &store, nullptr);
        QVERIFY(!binds.isDirty());
        QCOMPARE(binds.binds().size(), 1);
        QVERIFY(!binds.addBind(QString(), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("NotAMod+Return"), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("Super+"), QStringLiteral("afterglow")));
        QVERIFY(!binds.addBind(QStringLiteral("Super+A"), QStringLiteral("\"\"")));
        QVERIFY(binds.addBind(QStringLiteral("Super+E"), QStringLiteral("afterglow --title \"two words\"")));
        QCOMPARE(binds.binds().size(), 2);
        QCOMPARE(binds.binds().at(1).toMap().value(QLatin1String("id")).toString(), QStringLiteral("bind-2"));
        // Removing bind-1 and adding another bind must not collide with bind-2.
        QVERIFY(binds.removeBind(0));
        QVERIFY(binds.addBind(QStringLiteral("Super+Q"), QStringLiteral("afterglow")));
        QCOMPARE(binds.binds().at(1).toMap().value(QLatin1String("id")).toString(), QStringLiteral("bind-1"));

        // Restore bind-1 via discard and re-apply after adding a second bind to check extra-key & arg preservation.
        binds.discard();
        QCOMPARE(binds.binds().size(), 1);
        QVERIFY(binds.addBind(QStringLiteral("Super+E"), QStringLiteral("afterglow --title \"two words\"")));
        QSignalSpy bindsApplySpy(&binds, &BindsPageController::applyResult);
        binds.apply();
        QCOMPARE(bindsApplySpy.count(), 1);
        QCOMPARE(bindsApplySpy.first().first().toBool(), true);
        QVERIFY(!binds.isDirty());

        QJsonArray writtenBinds;
        QString err;
        QVERIFY(store.readSectionArray(QStringLiteral("binds"), writtenBinds, err));
        QCOMPARE(writtenBinds.size(), 2);
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("customMeta")).toString(),
                 QStringLiteral("keep-me"));
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("command")).toArray().at(2).toString(),
                 QStringLiteral("my \"terminal\""));
        QCOMPARE(writtenBinds.at(0).toObject().value(QLatin1String("command")).toArray().at(3).toString(),
                 QStringLiteral("a\\b"));
        QCOMPARE(writtenBinds.at(1).toObject().value(QLatin1String("command")).toArray().at(2).toString(),
                 QStringLiteral("two words"));

        QVERIFY(mgr.reload());
        QCOMPARE(mgr.data().binds.size(), std::size_t{2});
        QCOMPARE(QString::fromStdString(mgr.data().binds[0].combo), QStringLiteral("Super+Return"));

        // About page controller
        AboutPageController about(QStringLiteral("phosphor:about"));
        QVERIFY(!about.isDirty());
        QVERIFY(!about.version().isEmpty());
    }

    void testLiveIpcRoundTripWithHeadlessCompositor()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QFile::setPermissions(dir.path(),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const QByteArray prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        const bool hadRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        auto runtimeGuard = qScopeGuard([&]() {
            if (hadRuntimeDir) {
                qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
            } else {
                qunsetenv("XDG_RUNTIME_DIR");
            }
        });
        const QString cfgPath = dir.filePath(QStringLiteral("config.json"));
        const QString sockPath = dir.filePath(QStringLiteral("phosphor-control-test.sock"));

        Compositor comp;
        OutputSpec spec;
        spec.name = "HEADLESS-1";
        spec.width = 1920;
        spec.height = 1080;
        spec.scale = 1.0;
        std::vector<OutputSpec> specs{spec};
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::move(specs))));
        QCOMPARE(comp.outputs().size(), std::size_t{1});
        const OutputId oid = comp.outputs().ids().front();
        QVERIFY(oid.isValid());

        PhosphorConfigManager configMgr(cfgPath);
        QVERIFY(configMgr.reload());
        configMgr.applyTo(comp);

        PhosphorIpc::IpcRouter router;
        OutputsIpcTarget outputsTarget(&comp, nullptr, &router);
        ConfigIpcTarget configTarget(&configMgr, &comp, nullptr, nullptr, &router);
        BindsIpcTarget bindsTarget(&comp, &configMgr, nullptr, nullptr, &router);
        EffectsIpcTarget effectsTarget(&comp, &router);
        QVERIFY(router.registerTarget(QStringLiteral("outputs"), &outputsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("config"), &configTarget));
        QVERIFY(router.registerTarget(QStringLiteral("binds"), &bindsTarget));
        QVERIFY(router.registerTarget(QStringLiteral("effects"), &effectsTarget));
        QVERIFY(router.start(sockPath));

        PhosphorIpcBridge ipc(sockPath);
        PhosphorConfigStore store(cfgPath, &ipc);
        OutputsPageController outputsCtrl(QStringLiteral("phosphor:outputs"), &store, &ipc);
        EffectsPageController effectsCtrl(QStringLiteral("phosphor:effects"), &store, &ipc);
        BindsPageController bindsCtrl(QStringLiteral("phosphor:binds"), &store, &ipc);

        ipc.start();
        QTRY_VERIFY_WITH_TIMEOUT(ipc.isConnected(), 2000);
        QTRY_COMPARE_WITH_TIMEOUT(outputsCtrl.outputs().size(), 1, 2000);
        QCOMPARE(outputsCtrl.outputs().first().toMap().value(QLatin1String("name")).toString(),
                 QStringLiteral("HEADLESS-1"));

        // Live output scale via IPC.
        QSignalSpy liveSpy(&outputsCtrl, &OutputsPageController::liveActionFinished);
        outputsCtrl.applyOutputScale(QStringLiteral("HEADLESS-1"), 1.5);
        QTRY_COMPARE_WITH_TIMEOUT(liveSpy.count(), 1, 2000);
        QCOMPARE(liveSpy.first().first().toBool(), true);
        QVERIFY(std::abs(comp.outputs().hot(oid)->fractionalScale - 1.5) < 1e-3);

        // Display policy apply pushes VRR + tearing live and persists to config.json.
        outputsCtrl.setVrrMode(QStringLiteral("fullscreen"));
        outputsCtrl.setAllowTearing(true);
        outputsCtrl.setHdr(true);
        outputsCtrl.setSdrBrightnessNits(250.0);
        outputsCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(comp.vrrMode(), VrrMode::Fullscreen, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.allowTearing(), true, 2000);

        // Effects apply pushes animations, blur, and wobbly live.
        effectsCtrl.setAnimationsEnabled(false);
        effectsCtrl.setBlurEnabled(true);
        effectsCtrl.setBlurRadiusPx(24);
        effectsCtrl.setBlurStrength(0.6);
        effectsCtrl.setWobblyEnabled(true);
        effectsCtrl.apply();
        QTRY_COMPARE_WITH_TIMEOUT(comp.effectsConfig().wobblyEnabled, true, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.effectsConfig().blurRadiusPx, std::uint16_t{24}, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(comp.effectsConfig().animationsEnabled, false, 2000);

        // Binds apply writes config and triggers binds.reload live.
        QVERIFY(bindsCtrl.addBind(QStringLiteral("Super+T"), QStringLiteral("afterglow")));
        bindsCtrl.apply();
        QTRY_VERIFY_WITH_TIMEOUT(bindsCtrl.liveBinds().size() >= 1, 2000);

        // Blocking call wire-protocol round-trip (valid call succeeds, error frame returns false).
        {
            std::atomic<bool> done{false};
            bool okValid = false;
            bool okInvalid = true;
            std::unique_ptr<QThread> worker(QThread::create([&]() {
                okValid = ipc.callBlocking(QStringLiteral("config"), QStringLiteral("reload"), {}, 2000);
                okInvalid = ipc.callBlocking(QStringLiteral("config"), QStringLiteral("noSuchMethod"), {}, 2000);
                done.store(true);
            }));
            worker->start();
            QTRY_VERIFY_WITH_TIMEOUT(done.load(), 3000);
            worker->wait();
            QVERIFY(okValid);
            QVERIFY(!okInvalid);
        }

        ipc.stop();
        router.stop();
        router.unregisterTarget(QStringLiteral("effects"), &effectsTarget);
        router.unregisterTarget(QStringLiteral("binds"), &bindsTarget);
        router.unregisterTarget(QStringLiteral("config"), &configTarget);
        router.unregisterTarget(QStringLiteral("outputs"), &outputsTarget);
    }
};

QTEST_GUILESS_MAIN(TestPhase14ControlModule)
#include "test_phase14_control_module.moc"

// SPDX-FileCopyrightText: 2026 Phosphor Works Team
// SPDX-License-Identifier: GPL-3.0-or-later

#include <backend/HeadlessBackend.h>
#include <core/Compositor.h>
#include <core/Effects.h>
#include <core/FrameArena.h>
#include <core/FramePlan.h>
#include <gpu/AsyncShaderBaker.h>
#include <gpu/CustomShaderRenderer.h>
#include <gpu/GpuDevice.h>
#include <gpu/MotionRuntime.h>
#include <gpu/Renderer.h>
#include <gpu/ShaderParamDecode.h>
#include <gpu/UserTextureCache.h>
#include <qpa/PhosphorPlatformIntegration.h>

#include <PhosphorAnimation/AnimationShaderRegistry.h>

#include <QHash>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtPlugin>
#include <QtTest>

Q_IMPORT_PLUGIN(PhosphorIntegrationPlugin)

#include <array>
#include <chrono>
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <vector>

using namespace Phosphor;

namespace {

struct ScopedTestEnv
{
    QTemporaryDir dir;
    QByteArray prevRuntime;
    bool hadRuntime = false;

    ScopedTestEnv()
    {
        hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        if (hadRuntime) {
            prevRuntime = qgetenv("XDG_RUNTIME_DIR");
        }
        if (dir.isValid()) {
            qputenv("XDG_RUNTIME_DIR", dir.path().toUtf8());
        }
    }

    ~ScopedTestEnv()
    {
        if (hadRuntime) {
            qputenv("XDG_RUNTIME_DIR", prevRuntime);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }
};

struct CountingMemoryResource final : public std::pmr::memory_resource
{
    int upstreamAllocations = 0;

protected:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override
    {
        ++upstreamAllocations;
        return std::pmr::new_delete_resource()->allocate(bytes, alignment);
    }

    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
    }

    bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override
    {
        return this == &other;
    }
};

OutputSpec makeOutputSpec(std::int32_t w, std::int32_t h, std::int32_t x = 0, std::int32_t y = 0)
{
    OutputSpec spec;
    spec.width = w;
    spec.height = h;
    spec.x = x;
    spec.y = y;
    spec.scale = 1.0;
    return spec;
}

bool writeFileText(const QString& path, const QString& text)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        return false;
    }
    return f.write(text.toUtf8()) == text.toUtf8().size();
}

} // namespace

class Phase12CustomShadersTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void asyncShaderBakerWorkerThreadErrorLatchAndHotReload()
    {
        AsyncShaderBaker baker;
        const QString animDir = QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR);
        const QString sharedDir = animDir + QStringLiteral("/shared");

        // 1. Bake bundled fly-in pack off the main thread.
        ShaderProgramSpec flyInSpec;
        flyInSpec.packId = QStringLiteral("fly-in");
        flyInSpec.vertexShaderPath = animDir + QStringLiteral("/fly-in/effect.vert");
        flyInSpec.fragmentShaderPath = animDir + QStringLiteral("/fly-in/effect.frag");
        flyInSpec.includePaths = {sharedDir};
        flyInSpec.entryPrologue = PhosphorAnimationShaders::AnimationShaderRegistry::animationEntryPrologue();
        flyInSpec.entryCandidates = PhosphorAnimationShaders::AnimationShaderRegistry::animationEntryCandidates();

        const std::uint64_t flyId = baker.requestCompile(flyInSpec);
        QVERIFY(flyId != 0);
        // Requesting the identical spec returns the same program ID without re-queuing.
        QCOMPARE(baker.requestCompile(flyInSpec), flyId);
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(15000)));
        QCOMPARE(baker.mainThreadBakeCount(), std::uint64_t{0});
        QCOMPARE(baker.workerBakeCount(), std::uint64_t{1});

        const auto flyProg = baker.lookup(flyId);
        QVERIFY(flyProg.has_value());
        QCOMPARE(flyProg->state, ShaderBakeState::Ready);
        QVERIFY(flyProg->vertexShader.isValid());
        QVERIFY(flyProg->fragmentShader.isValid());
        QVERIFY(flyProg->error.isEmpty());
        QVERIFY(!flyProg->watchedPaths.isEmpty());

        // 2. Fail-closed error latching on invalid GLSL.
        ShaderProgramSpec brokenSpec;
        brokenSpec.packId = QStringLiteral("broken-test");
        brokenSpec.vertexSource = QStringLiteral(
            "#version 450\n"
            "layout(location = 0) in vec2 position;\n"
            "layout(location = 1) in vec2 texCoord;\n"
            "layout(location = 0) out vec2 vTexCoord;\n"
            "void main() { vTexCoord = texCoord; gl_Position = vec4(position, 0.0, 1.0); }\n");
        brokenSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = this_symbol_does_not_exist; }\n");

        const std::uint64_t brokenId = baker.requestCompile(brokenSpec);
        QVERIFY(brokenId != 0);
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(10000)));
        const std::uint64_t bakesAfterFail = baker.workerBakeCount();
        QCOMPARE(baker.mainThreadBakeCount(), std::uint64_t{0});

        const auto brokenProg = baker.lookup(brokenId);
        QVERIFY(brokenProg.has_value());
        QCOMPARE(brokenProg->state, ShaderBakeState::Failed);
        QVERIFY(!brokenProg->error.isEmpty());
        // Re-requesting the latched failing spec must NOT retry automatically.
        QCOMPARE(baker.requestCompile(brokenSpec), brokenId);
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(2000)));
        QCOMPARE(baker.workerBakeCount(), bakesAfterFail);

        // 3. Transitive #include hot-reload invalidation clears failure latches and increments generation.
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString incPath = tempDir.path() + QStringLiteral("/tint.glsl");
        const QString vertPath = tempDir.path() + QStringLiteral("/hot.vert");
        const QString fragPath = tempDir.path() + QStringLiteral("/hot.frag");

        QVERIFY(writeFileText(incPath, QStringLiteral("vec4 hotColor() { return vec4(1.0, 0.0, 0.0, 1.0); }\n")));
        QVERIFY(writeFileText(
            vertPath,
            QStringLiteral("#version 450\n"
                           "layout(location = 0) in vec2 position;\n"
                           "layout(location = 1) in vec2 texCoord;\n"
                           "layout(location = 0) out vec2 vTexCoord;\n"
                           "void main() { vTexCoord = texCoord; gl_Position = vec4(position, 0.0, 1.0); }\n")));
        QVERIFY(writeFileText(fragPath,
                              QStringLiteral("#version 450\n"
                                             "#include \"tint.glsl\"\n"
                                             "layout(location = 0) in vec2 vTexCoord;\n"
                                             "layout(location = 0) out vec4 fragColor;\n"
                                             "void main() { fragColor = hotColor(); }\n")));

        ShaderProgramSpec hotSpec;
        hotSpec.packId = QStringLiteral("hot-pack");
        hotSpec.vertexShaderPath = vertPath;
        hotSpec.fragmentShaderPath = fragPath;
        hotSpec.includePaths = {tempDir.path()};

        const std::uint64_t hotId = baker.requestCompile(hotSpec);
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(10000)));
        const auto hotV1 = baker.lookup(hotId);
        QVERIFY(hotV1.has_value());
        QCOMPARE(hotV1->state, ShaderBakeState::Ready);
        QCOMPARE(hotV1->generation, std::uint64_t{1});

        // Break the included header, notify hot-reload -> latches Failed on generation 2.
        QVERIFY(writeFileText(incPath, QStringLiteral("vec4 hotColor() { return broken_expr; }\n")));
        QCOMPARE(baker.notifyPathChanged(incPath), std::size_t{1});
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(10000)));
        const auto hotV2 = baker.lookup(hotId);
        QVERIFY(hotV2.has_value());
        QCOMPARE(hotV2->state, ShaderBakeState::Failed);
        QCOMPARE(hotV2->generation, std::uint64_t{2});

        // Fix the included header, notify hot-reload -> recovers to Ready on generation 3.
        QVERIFY(writeFileText(incPath, QStringLiteral("vec4 hotColor() { return vec4(0.0, 1.0, 0.0, 1.0); }\n")));
        QCOMPARE(baker.notifyPathChanged(incPath), std::size_t{1});
        QVERIFY(baker.waitForIdle(std::chrono::milliseconds(10000)));
        const auto hotV3 = baker.lookup(hotId);
        QVERIFY(hotV3.has_value());
        QCOMPARE(hotV3->state, ShaderBakeState::Ready);
        QCOMPARE(hotV3->generation, std::uint64_t{3});
        QCOMPARE(baker.mainThreadBakeCount(), std::uint64_t{0});
    }

    void customShaderQuadSurfaceExtentGridUserTexturesAndAudio()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(240, 160)}),
                          "phosphor-p12-custom-quad"));
        QCOMPARE(comp.outputs().size(), std::size_t{1});
        const OutputId outId = comp.outputs().ids().front();

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        auto cleanup = qScopeGuard([&]() {
            renderer.setPlanAugmentCallback(nullptr, nullptr);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });
        renderer.onOutputAdded(outId, 240, 160);

        // Bake a surface-extent shader reading AnimationUniforms (iAnchorPosInFbo, iAnchorSize),
        // uTexture1 (binding 12 from UserTextureCache), and uAudioSpectrum (binding 10).
        const QString animShared = QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR) + QStringLiteral("/shared");
        ShaderProgramSpec spec;
        spec.packId = QStringLiteral("test-surface-extent");
        spec.includePaths = {animShared};
        spec.vertexSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 position;\n"
            "layout(location = 1) in vec2 texCoord;\n"
            "layout(location = 0) out vec2 vTexCoord;\n"
            "void main() {\n"
            "    vTexCoord = texCoord;\n"
            "    gl_Position = qt_Matrix * vec4(position, 0.0, 1.0);\n"
            "}\n");
        spec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "#include <audio.glsl>\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() {\n"
            "    vec2 px = vTexCoord * iResolution.xy;\n"
            "    vec2 local = (px - iAnchorPosInFbo) / max(iAnchorSize, vec2(1.0));\n"
            "    if (local.x < 0.0 || local.y < 0.0 || local.x > 1.0 || local.y > 1.0) {\n"
            "        fragColor = vec4(0.0);\n"
            "        return;\n"
            "    }\n"
            "    float greenTex = texture(uTexture1, local).g;\n"
            "    float redAudio = (iAudioSpectrumSize > 0) ? texture(uAudioSpectrum, vec2(0.5, 0.5)).r : 0.0;\n"
            "    fragColor = vec4(redAudio, greenTex, 0.1, 1.0);\n"
            "}\n");

        const std::uint64_t progId = renderer.shaderBaker().requestCompile(spec);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        const auto prog = renderer.shaderBaker().lookup(progId);
        QVERIFY(prog.has_value() && prog->state == ShaderBakeState::Ready);
        QCOMPARE(renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});

        // Register a solid green user texture in UserTextureCache and push a strong audio spectrum.
        QImage greenImg(16, 16, QImage::Format_RGBA8888_Premultiplied);
        greenImg.fill(QColor(0, 220, 0, 255));
        const std::uint64_t userTexHandle = renderer.userTextureCache().acquireFromImage(
            QStringLiteral("test-green"), greenImg, QStringLiteral("clamp"));
        QVERIFY(userTexHandle != 0);

        const std::array<float, 8> audioBars{0.85f, 0.85f, 0.85f, 0.85f, 0.85f, 0.85f, 0.85f, 0.85f};
        renderer.setAudioSpectrum(audioBars);

        struct AugmentCtx
        {
            std::uint64_t progId = 0;
            std::uint64_t userTexHandle = 0;
            std::uint16_t gridSubdivisions = 48;
        } ctx{progId, userTexHandle, 48};

        renderer.setPlanAugmentCallback(
            [](void* ud, const Compositor&, OutputFramePlan& plan) {
                auto* c = static_cast<AugmentCtx*>(ud);
                CustomShaderDrawData cd;
                cd.programId = c->progId;
                cd.gridSubdivisions = c->gridSubdivisions;
                cd.fboExtent = CustomShaderFboExtent::Surface;
                cd.blendMode = CustomShaderBlendMode::PremultipliedAlpha;
                cd.needsAudio = true;
                cd.userTextureHandles[1] = c->userTexHandle;
                cd.userTextureIsCached[1] = true;
                const RectI dstPx =
                    cd.populateExtentGeometry(RectI{60, 40, 120, 80}, RectI{0, 0, plan.pixelWidth, plan.pixelHeight},
                                              plan.pixelWidth, plan.pixelHeight, plan.scale);
                const auto idx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                QuadDrawItem item;
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = dstPx;
                item.customShaderIndex = idx;
                item.opacity = 1.0f;
                plan.draws.push_back(item);
            },
            &ctx);

        // Capture frame 1 at 48x48 tessellation.
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QImage img1;
        QVERIFY(renderer.captureOutput(comp, outId, img1));
        QCOMPARE(img1.size(), QSize(240, 160));
        const QColor inside = img1.pixelColor(120, 80);
        QVERIFY2(
            inside.red() > 170 && inside.green() > 170,
            qPrintable(QStringLiteral("Expected yellow (audio red + userTex green) inside anchor, got r=%1 g=%2 b=%3")
                           .arg(inside.red())
                           .arg(inside.green())
                           .arg(inside.blue())));
        const QColor outside = img1.pixelColor(10, 10);
        QVERIFY2(outside.red() < 60 && outside.green() < 60,
                 qPrintable(QStringLiteral("Expected dark background outside anchor, got r=%1 g=%2 b=%3")
                                .arg(outside.red())
                                .arg(outside.green())
                                .arg(outside.blue())));
        QCOMPARE(renderer.customShaders().cachedGridMeshCount(), std::size_t{1});
        QCOMPARE(renderer.customShaders().cachedPipelineCount(), std::size_t{1});

        // Capture frame 2 at the same key -> pipeline cache hit (no new pipeline created).
        const std::uint64_t hitsBefore = renderer.customShaders().pipelineCacheHits();
        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});
        QImage img2;
        QVERIFY(renderer.captureOutput(comp, outId, img2));
        QVERIFY(renderer.customShaders().pipelineCacheHits() > hitsBefore);
        QCOMPARE(renderer.customShaders().cachedPipelineCount(), std::size_t{1});

        // Switch gridSubdivisions to 16 -> distinct pipeline cache entry and 2 cached grid meshes.
        ctx.gridSubdivisions = 16;
        QCOMPARE(renderer.renderFrame(comp, 48, true), std::uint32_t{1});
        QImage img3;
        QVERIFY(renderer.captureOutput(comp, outId, img3));
        const QColor insideGrid16 = img3.pixelColor(120, 80);
        QVERIFY2(insideGrid16.red() > 170 && insideGrid16.green() > 170,
                 qPrintable(QStringLiteral("Expected yellow inside 16x16 grid anchor, got r=%1 g=%2 b=%3")
                                .arg(insideGrid16.red())
                                .arg(insideGrid16.green())
                                .arg(insideGrid16.blue())));
        const QColor outsideGrid16 = img3.pixelColor(10, 10);
        QVERIFY2(outsideGrid16.red() < 60 && outsideGrid16.green() < 60,
                 qPrintable(QStringLiteral("Expected dark outside 16x16 grid anchor, got r=%1 g=%2 b=%3")
                                .arg(outsideGrid16.red())
                                .arg(outsideGrid16.green())
                                .arg(outsideGrid16.blue())));
        QCOMPARE(renderer.customShaders().cachedGridMeshCount(), std::size_t{2});
        QCOMPARE(renderer.customShaders().cachedPipelineCount(), std::size_t{2});

        // Verify UserTextureCache LRU eviction under a tiny budget (2 entries max).
        UserTextureCache smallCache(/*maxBytes=*/1024u * 1024u, /*maxEntries=*/2u);
        QImage aImg(8, 8, QImage::Format_RGBA8888_Premultiplied);
        aImg.fill(Qt::red);
        QImage bImg(8, 8, QImage::Format_RGBA8888_Premultiplied);
        bImg.fill(Qt::green);
        QImage cImg(8, 8, QImage::Format_RGBA8888_Premultiplied);
        cImg.fill(Qt::blue);
        const std::uint64_t ha = smallCache.acquireFromImage(QStringLiteral("a"), aImg);
        const std::uint64_t hb = smallCache.acquireFromImage(QStringLiteral("b"), bImg);
        QRhiCommandBuffer* cb = nullptr;
        QCOMPARE(gpu.rhi()->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
        bool uploadOk1 = false;
        {
            QRhiResourceUpdateBatch* batch1 = gpu.rhi()->nextResourceUpdateBatch();
            uploadOk1 = smallCache.uploadDirty(gpu.rhi(), batch1, 1);
            cb->resourceUpdate(batch1);
            QCOMPARE(gpu.rhi()->endOffscreenFrame(), QRhi::FrameOpSuccess);
        }
        QVERIFY(uploadOk1);
        gpu.rhi()->finish();
        // Touch ha on frame 2 so hb is the least recently used, then insert hc on frame 3.
        QVERIFY(smallCache.resolve(ha, 2).texture != nullptr);
        const std::uint64_t hc = smallCache.acquireFromImage(QStringLiteral("c"), cImg);
        QCOMPARE(gpu.rhi()->beginOffscreenFrame(&cb), QRhi::FrameOpSuccess);
        bool uploadOk2 = false;
        {
            QRhiResourceUpdateBatch* batch2 = gpu.rhi()->nextResourceUpdateBatch();
            uploadOk2 = smallCache.uploadDirty(gpu.rhi(), batch2, 3);
            cb->resourceUpdate(batch2);
            QCOMPARE(gpu.rhi()->endOffscreenFrame(), QRhi::FrameOpSuccess);
        }
        QVERIFY(uploadOk2);
        gpu.rhi()->finish();
        QCOMPARE(smallCache.entryCount(), std::size_t{2});
        QVERIFY(smallCache.evictionCount() >= 1u);
        QVERIFY(smallCache.resolve(ha, 4).texture != nullptr);
        QVERIFY(smallCache.resolve(hc, 4).texture != nullptr);
        QVERIFY(smallCache.resolve(hb, 4).texture == nullptr);
        smallCache.clear();

        // The three pack controllers keep the handle of each pack texture. The cache evicts its
        // least recently used entry, and a kept handle of that entry binds nothing: the lookup must
        // drop it and load the file again. One entry of room, two files, and the real eviction.
        QTemporaryDir texDir;
        QVERIFY(texDir.isValid());
        const QString fileA = texDir.filePath(QStringLiteral("a.png"));
        const QString fileB = texDir.filePath(QStringLiteral("b.png"));
        QVERIFY(aImg.save(fileA));
        QVERIFY(bImg.save(fileB));
        UserTextureCache oneEntry(/*maxBytes=*/1024u * 1024u, /*maxEntries=*/1u);
        QHash<QString, std::uint64_t> handles;
        const QString wrap = QStringLiteral("clamp");
        const auto uploadFrame = [&](std::uint64_t serial) {
            QRhiCommandBuffer* frameCb = nullptr;
            if (gpu.rhi()->beginOffscreenFrame(&frameCb) != QRhi::FrameOpSuccess) {
                return false;
            }
            QRhiResourceUpdateBatch* frameBatch = gpu.rhi()->nextResourceUpdateBatch();
            const bool ok = oneEntry.uploadDirty(gpu.rhi(), frameBatch, serial);
            frameCb->resourceUpdate(frameBatch);
            const bool ended = gpu.rhi()->endOffscreenFrame() == QRhi::FrameOpSuccess;
            gpu.rhi()->finish();
            return ok && ended;
        };
        const std::uint64_t firstA = acquirePackTexture(oneEntry, handles, QStringLiteral("a"), fileA, wrap);
        QVERIFY(firstA != 0);
        QVERIFY(uploadFrame(10));
        QCOMPARE(acquirePackTexture(oneEntry, handles, QStringLiteral("a"), fileA, wrap), firstA);
        const std::uint64_t firstB = acquirePackTexture(oneEntry, handles, QStringLiteral("b"), fileB, wrap);
        QVERIFY(firstB != 0);
        QVERIFY(uploadFrame(12));
        QVERIFY(!oneEntry.contains(firstA));
        QCOMPARE(cachedPackTexture(oneEntry, handles, QStringLiteral("a")), std::uint64_t{0});
        const std::uint64_t secondA = acquirePackTexture(oneEntry, handles, QStringLiteral("a"), fileA, wrap);
        QVERIFY(secondA != 0);
        QVERIFY(secondA != firstA);
        QVERIFY(oneEntry.contains(secondA));
        oneEntry.clear();
    }

    void multipassShaderPassOpsAndDeviceLossRecovery()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(160, 120)}),
                          "phosphor-p12-multipass"));
        QCOMPARE(comp.outputs().size(), std::size_t{1});
        const OutputId outId = comp.outputs().ids().front();

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        auto cleanup = qScopeGuard([&]() {
            renderer.setPlanAugmentCallback(nullptr, nullptr);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });
        renderer.onOutputAdded(outId, 160, 120);

        const QString animShared = QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR) + QStringLiteral("/shared");
        ShaderProgramSpec multiSpec;
        multiSpec.packId = QStringLiteral("test-multipass");
        multiSpec.includePaths = {animShared};
        multiSpec.vertexSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 position;\n"
            "layout(location = 1) in vec2 texCoord;\n"
            "layout(location = 0) out vec2 vTexCoord;\n"
            "void main() { vTexCoord = texCoord; gl_Position = qt_Matrix * vec4(position, 0.0, 1.0); }\n");
        multiSpec.bufferSources = {
            QStringLiteral("#version 450\n"
                           "#include <animation_uniforms.glsl>\n"
                           "layout(location = 0) in vec2 vTexCoord;\n"
                           "layout(location = 0) out vec4 fragColor;\n"
                           "void main() { fragColor = vec4(0.1, 0.85, 0.95, 1.0); }\n")};
        multiSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(binding = 2) uniform sampler2D iChannel0;\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = texture(iChannel0, vTexCoord); }\n");

        const std::uint64_t multiId = renderer.shaderBaker().requestCompile(multiSpec);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        const auto multiProg = renderer.shaderBaker().lookup(multiId);
        QVERIFY(multiProg.has_value() && multiProg->state == ShaderBakeState::Ready);
        QCOMPARE(multiProg->bufferShaders.size(), 1);
        QCOMPARE(renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});

        // Bake single-pass shaders for FullscreenTransitionPass (green) and PointerTrailPass (magenta).
        ShaderProgramSpec transitionSpec;
        transitionSpec.packId = QStringLiteral("test-fullscreen-transition");
        transitionSpec.includePaths = {animShared};
        transitionSpec.vertexSource = multiSpec.vertexSource;
        transitionSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = vec4(0.1, 0.9, 0.15, 1.0); }\n");
        const std::uint64_t transitionId = renderer.shaderBaker().requestCompile(transitionSpec);

        ShaderProgramSpec trailSpec;
        trailSpec.packId = QStringLiteral("test-pointer-trail");
        trailSpec.includePaths = {animShared};
        trailSpec.vertexSource = multiSpec.vertexSource;
        trailSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = vec4(0.9, 0.1, 0.8, 1.0); }\n");
        const std::uint64_t trailId = renderer.shaderBaker().requestCompile(trailSpec);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        const auto transitionProg = renderer.shaderBaker().lookup(transitionId);
        const auto trailProg = renderer.shaderBaker().lookup(trailId);
        QVERIFY(transitionProg.has_value() && transitionProg->state == ShaderBakeState::Ready);
        QVERIFY(trailProg.has_value() && trailProg->state == ShaderBakeState::Ready);

        struct MultiCtx
        {
            std::uint64_t multiId = 0;
            std::uint64_t transitionId = 0;
            std::uint64_t trailId = 0;
        } ctx{multiId, transitionId, trailId};

        renderer.setPlanAugmentCallback(
            [](void* ud, const Compositor&, OutputFramePlan& plan) {
                auto* c = static_cast<MultiCtx*>(ud);
                // 1. SurfaceChainComposite (multipass cyan covering left strip).
                CustomShaderDrawData surfCd;
                surfCd.programId = c->multiId;
                surfCd.instanceKey = 77u;
                surfCd.bufferCount = 1;
                surfCd.resolution = {60.0f, 120.0f};
                const auto idx0 = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(surfCd);
                QuadDrawItem surfItem;
                surfItem.op = DrawOpKind::SurfaceChainComposite;
                surfItem.dstPixels = RectI{0, 0, 60, 120};
                surfItem.customShaderIndex = idx0;
                plan.draws.push_back(surfItem);

                // 2. FullscreenTransitionPass (green covering center strip).
                CustomShaderDrawData transCd;
                transCd.programId = c->transitionId;
                transCd.resolution = {50.0f, 120.0f};
                const auto idx1 = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(transCd);
                QuadDrawItem transItem;
                transItem.op = DrawOpKind::FullscreenTransitionPass;
                transItem.dstPixels = RectI{60, 0, 50, 120};
                transItem.customShaderIndex = idx1;
                plan.draws.push_back(transItem);

                // 3. PointerTrailPass (magenta covering right strip).
                CustomShaderDrawData ptrCd;
                ptrCd.programId = c->trailId;
                ptrCd.resolution = {50.0f, 120.0f};
                const auto idx2 = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(ptrCd);
                QuadDrawItem ptrItem;
                ptrItem.op = DrawOpKind::PointerTrailPass;
                ptrItem.dstPixels = RectI{110, 0, 50, 120};
                ptrItem.customShaderIndex = idx2;
                plan.draws.push_back(ptrItem);
            },
            &ctx);

        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{1});
        QImage beforeLoss;
        QVERIFY(renderer.captureOutput(comp, outId, beforeLoss));
        const QColor leftBefore = beforeLoss.pixelColor(30, 60);
        const QColor centerBefore = beforeLoss.pixelColor(85, 60);
        const QColor rightBefore = beforeLoss.pixelColor(135, 60);
        QVERIFY2(leftBefore.green() > 170 && leftBefore.blue() > 170 && leftBefore.red() < 60,
                 qPrintable(QStringLiteral("Expected multipass cyan on left, got r=%1 g=%2 b=%3")
                                .arg(leftBefore.red())
                                .arg(leftBefore.green())
                                .arg(leftBefore.blue())));
        QVERIFY2(centerBefore.green() > 170 && centerBefore.red() < 60 && centerBefore.blue() < 80,
                 qPrintable(QStringLiteral("Expected transition green in center, got r=%1 g=%2 b=%3")
                                .arg(centerBefore.red())
                                .arg(centerBefore.green())
                                .arg(centerBefore.blue())));
        QVERIFY2(rightBefore.red() > 170 && rightBefore.blue() > 150 && rightBefore.green() < 60,
                 qPrintable(QStringLiteral("Expected pointer trail magenta on right, got r=%1 g=%2 b=%3")
                                .arg(rightBefore.red())
                                .arg(rightBefore.green())
                                .arg(rightBefore.blue())));
        QCOMPARE(renderer.customShaders().multipassInstanceCount(), std::size_t{1});

        // Full GPU device-loss recovery must rebuild custom pipelines and multipass targets seamlessly.
        QVERIFY(renderer.recoverFromDeviceLoss(comp));
        QCOMPARE(renderer.customShaders().cachedPipelineCount(), std::size_t{0});
        QCOMPARE(renderer.customShaders().multipassInstanceCount(), std::size_t{0});

        QCOMPARE(renderer.renderFrame(comp, 32, true), std::uint32_t{1});
        QImage afterLoss;
        QVERIFY(renderer.captureOutput(comp, outId, afterLoss));
        const QColor leftAfter = afterLoss.pixelColor(30, 60);
        const QColor centerAfter = afterLoss.pixelColor(85, 60);
        const QColor rightAfter = afterLoss.pixelColor(135, 60);
        QVERIFY2(leftAfter.green() > 170 && leftAfter.blue() > 170 && leftAfter.red() < 60,
                 qPrintable(QStringLiteral("Expected multipass cyan after recovery, got r=%1 g=%2 b=%3")
                                .arg(leftAfter.red())
                                .arg(leftAfter.green())
                                .arg(leftAfter.blue())));
        QVERIFY2(centerAfter.green() > 170 && centerAfter.red() < 60 && centerAfter.blue() < 80,
                 qPrintable(QStringLiteral("Expected transition green after recovery, got r=%1 g=%2 b=%3")
                                .arg(centerAfter.red())
                                .arg(centerAfter.green())
                                .arg(centerAfter.blue())));
        QVERIFY2(rightAfter.red() > 170 && rightAfter.blue() > 150 && rightAfter.green() < 60,
                 qPrintable(QStringLiteral("Expected pointer trail magenta after recovery, got r=%1 g=%2 b=%3")
                                .arg(rightAfter.red())
                                .arg(rightAfter.green())
                                .arg(rightAfter.blue())));
        QCOMPARE(renderer.shaderBaker().mainThreadBakeCount(), std::uint64_t{0});
    }

    void multiOutputCustomShaderFrameIsolation()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(160, 120, 0, 0),
                                                                                    makeOutputSpec(160, 120, 160, 0)}),
                          "phosphor-p12-multi-output"));
        QCOMPARE(comp.outputs().size(), std::size_t{2});
        const OutputId out0 = comp.outputs().ids()[0];
        const OutputId out1 = comp.outputs().ids()[1];

        GpuDevice gpu;
        if (!gpu.initVulkan(/*enableValidation=*/true, /*preferSoftware=*/true)) {
            QSKIP(qPrintable(QStringLiteral("Vulkan unavailable: ") + gpu.lastError()));
        }
        Renderer renderer;
        QVERIFY(renderer.init(&gpu));
        renderer.attachCompositor(comp);
        auto cleanup = qScopeGuard([&]() {
            renderer.setPlanAugmentCallback(nullptr, nullptr);
            renderer.detachCompositor(comp);
            renderer.shutdown();
            comp.shutdown();
            gpu.shutdown();
        });
        renderer.onOutputAdded(out0, 160, 120);
        renderer.onOutputAdded(out1, 160, 120);

        // One shared shader reading customColor[0] from UBO proves per-output UBO/SRB slots do not alias.
        const QString animShared = QStringLiteral(PHOSPHOR_ANIMATION_PACKS_DIR) + QStringLiteral("/shared");
        ShaderProgramSpec colorSpec;
        colorSpec.packId = QStringLiteral("test-multi-output-color");
        colorSpec.includePaths = {animShared};
        colorSpec.vertexSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 position;\n"
            "layout(location = 1) in vec2 texCoord;\n"
            "layout(location = 0) out vec2 vTexCoord;\n"
            "void main() { vTexCoord = texCoord; gl_Position = qt_Matrix * vec4(position, 0.0, 1.0); }\n");
        colorSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = vec4(customColors[0].rgb, 1.0); }\n");
        const std::uint64_t progId = renderer.shaderBaker().requestCompile(colorSpec);
        // Also bake a multipass shader with default instanceKey == 0 to verify per-output multipass slot isolation.
        ShaderProgramSpec multiColorSpec;
        multiColorSpec.packId = QStringLiteral("test-multi-output-multipass");
        multiColorSpec.includePaths = {animShared};
        multiColorSpec.vertexSource = colorSpec.vertexSource;
        multiColorSpec.bufferSources = {
            QStringLiteral("#version 450\n"
                           "#include <animation_uniforms.glsl>\n"
                           "layout(location = 0) in vec2 vTexCoord;\n"
                           "layout(location = 0) out vec4 fragColor;\n"
                           "void main() { fragColor = vec4(customColors[0].rgb, 1.0); }\n")};
        multiColorSpec.fragmentSource = QStringLiteral(
            "#version 450\n"
            "#include <animation_uniforms.glsl>\n"
            "layout(binding = 2) uniform sampler2D iChannel0;\n"
            "layout(location = 0) in vec2 vTexCoord;\n"
            "layout(location = 0) out vec4 fragColor;\n"
            "void main() { fragColor = texture(iChannel0, vTexCoord); }\n");
        const std::uint64_t multiProgId = renderer.shaderBaker().requestCompile(multiColorSpec);
        QVERIFY(renderer.shaderBaker().waitForIdle(std::chrono::milliseconds(15000)));
        const auto prog = renderer.shaderBaker().lookup(progId);
        const auto multiProg = renderer.shaderBaker().lookup(multiProgId);
        QVERIFY(prog.has_value() && prog->state == ShaderBakeState::Ready);
        QVERIFY(multiProg.has_value() && multiProg->state == ShaderBakeState::Ready);

        struct DualOutCtx
        {
            OutputId out0;
            OutputId out1;
            std::uint64_t progId = 0;
            std::uint64_t multiProgId = 0;
        } ctx{out0, out1, progId, multiProgId};

        renderer.setPlanAugmentCallback(
            [](void* ud, const Compositor&, OutputFramePlan& plan) {
                auto* c = static_cast<DualOutCtx*>(ud);
                // Left half: single-pass custom shader (red on out0, blue on out1).
                CustomShaderDrawData cd;
                cd.programId = c->progId;
                cd.resolution = {80.0f, static_cast<float>(plan.pixelHeight)};
                if (plan.output == c->out0) {
                    cd.customColors[0] = {0.95f, 0.1f, 0.1f, 1.0f};
                } else if (plan.output == c->out1) {
                    cd.customColors[0] = {0.1f, 0.15f, 0.95f, 1.0f};
                }
                const auto idx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                QuadDrawItem item;
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = RectI{0, 0, 80, plan.pixelHeight};
                item.customShaderIndex = idx;
                plan.draws.push_back(item);

                // Right half: multipass shader with default instanceKey == 0 (green on out0, yellow on out1).
                CustomShaderDrawData mcd;
                mcd.programId = c->multiProgId;
                mcd.instanceKey = 0;
                mcd.bufferCount = 1;
                mcd.resolution = {80.0f, static_cast<float>(plan.pixelHeight)};
                if (plan.output == c->out0) {
                    mcd.customColors[0] = {0.1f, 0.9f, 0.15f, 1.0f};
                } else if (plan.output == c->out1) {
                    mcd.customColors[0] = {0.95f, 0.9f, 0.1f, 1.0f};
                }
                const auto midx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(mcd);
                QuadDrawItem mitem;
                mitem.op = DrawOpKind::SurfaceChainComposite;
                mitem.dstPixels = RectI{80, 0, 80, plan.pixelHeight};
                mitem.customShaderIndex = midx;
                plan.draws.push_back(mitem);
            },
            &ctx);

        // Render both outputs in a single frame submission.
        QCOMPARE(renderer.renderFrame(comp, 16, true), std::uint32_t{2});
        QImage img0;
        QImage img1;
        QVERIFY(renderer.captureOutput(comp, out0, img0));
        QVERIFY(renderer.captureOutput(comp, out1, img1));

        const QColor p0 = img0.pixelColor(40, 60);
        const QColor p1 = img1.pixelColor(40, 60);
        QVERIFY2(p0.red() > 190 && p0.blue() < 60,
                 qPrintable(QStringLiteral("Expected red on output 0 left, got r=%1 g=%2 b=%3")
                                .arg(p0.red())
                                .arg(p0.green())
                                .arg(p0.blue())));
        QVERIFY2(p1.blue() > 190 && p1.red() < 60,
                 qPrintable(QStringLiteral("Expected blue on output 1 left, got r=%1 g=%2 b=%3")
                                .arg(p1.red())
                                .arg(p1.green())
                                .arg(p1.blue())));

        const QColor mp0 = img0.pixelColor(120, 60);
        const QColor mp1 = img1.pixelColor(120, 60);
        QVERIFY2(mp0.green() > 180 && mp0.red() < 60,
                 qPrintable(QStringLiteral("Expected multipass green on output 0 right, got r=%1 g=%2 b=%3")
                                .arg(mp0.red())
                                .arg(mp0.green())
                                .arg(mp0.blue())));
        QVERIFY2(mp1.red() > 180 && mp1.green() > 180 && mp1.blue() < 60,
                 qPrintable(QStringLiteral("Expected multipass yellow on output 1 right, got r=%1 g=%2 b=%3")
                                .arg(mp1.red())
                                .arg(mp1.green())
                                .arg(mp1.blue())));
        QCOMPARE(renderer.customShaders().multipassInstanceCount(), std::size_t{2});
    }

    void motionRuntimeOutputClocksCurvesSpringsAndCompositorHooks()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(800, 600, 0, 0),
                                                                                    makeOutputSpec(800, 600, 800, 0)}),
                          "phosphor-p12-motion"));
        QCOMPARE(comp.outputs().size(), std::size_t{2});
        const OutputId out60 = comp.outputs().ids()[0];
        const OutputId out144 = comp.outputs().ids()[1];

        MotionRuntime motion;
        int frameRequests = 0;
        motion.setFrameRequestCallback([&frameRequests](OutputId) {
            ++frameRequests;
        });
        motion.attachCompositor(comp);
        auto cleanup = qScopeGuard([&]() {
            motion.detachCompositor(comp);
            comp.shutdown();
        });

        // 1. Load all 8 bundled motion curves from phosphor-shader-packs.
        const int loadedCurves = motion.loadCurvesFromDirectory(QStringLiteral(PHOSPHOR_CURVES_DIR));
        QVERIFY2(loadedCurves >= 8,
                 qPrintable(QStringLiteral("Expected >= 8 bundled curves, got %1").arg(loadedCurves)));

        // 2. Mixed refresh-rate OutputClocks and epoch compatibility.
        motion.tickOutputClock(out60, 1'000'000'000ULL, 60.0);
        motion.tickOutputClock(out144, 1'000'000'000ULL, 144.0);
        OutputClock* clk60 = motion.outputClock(out60);
        OutputClock* clk144 = motion.outputClock(out144);
        QVERIFY(clk60 != nullptr && clk144 != nullptr);
        QCOMPARE(clk60->refreshRate(), 60.0);
        QCOMPARE(clk144->refreshRate(), 144.0);
        QVERIFY(PhosphorAnimation::IMotionClock::epochCompatible(clk60, clk144));
        // Idempotent requestFrame within a tick.
        clk60->requestFrame();
        clk60->requestFrame();
        QCOMPARE(frameRequests, 1);

        // 3. Configure a snappy Spring on ProfilePaths::WindowOpen and test retarget with PreserveVelocity.
        PhosphorAnimation::Profile springProfile;
        springProfile.curve = std::make_shared<PhosphorAnimation::Spring>(24.0, 0.75);
        motion.profileTree().setOverride(PhosphorAnimation::ProfilePaths::WindowOpen, springProfile);

        const std::uint64_t trackId =
            motion.startTrack(out60, PhosphorAnimation::ProfilePaths::WindowOpen, 200, 0.0, 100.0);
        QVERIFY(trackId != 0);
        QCOMPARE(motion.activeTrackCount(), std::size_t{1});

        motion.tickOutputClock(out60, 1'050'000'000ULL, 60.0);
        float p1 = 0.0f;
        bool active1 = false;
        QVERIFY(motion.stepTrack(trackId, p1, active1));
        QVERIFY(active1);
        QVERIFY(p1 > 5.0f && p1 < 120.0f);

        // Mid-flight retarget with PreserveVelocity and output rebind onto out144.
        QVERIFY(motion.retargetTrack(trackId, 200.0, PhosphorAnimation::RetargetPolicy::PreserveVelocity));
        motion.tickOutputClock(out144, 1'050'000'000ULL, 144.0);
        QVERIFY(motion.rebindTrackOutput(trackId, out144));
        motion.tickOutputClock(out144, 1'120'000'000ULL, 144.0);
        float p2 = 0.0f;
        bool active2 = false;
        QVERIFY(motion.stepTrack(trackId, p2, active2));
        QVERIFY(p2 > p1);

        // Settle the spring.
        for (int i = 1; i <= 60 && active2; ++i) {
            motion.tickOutputClock(out144, 1'120'000'000ULL + static_cast<std::uint64_t>(i) * 16'000'000ULL, 144.0);
            QVERIFY(motion.stepTrack(trackId, p2, active2));
        }
        QVERIFY(!active2);
        QVERIFY(std::abs(p2 - 200.0f) < 1.0f);
        motion.destroyTrack(trackId);
        QCOMPARE(motion.activeTrackCount(), std::size_t{0});

        // 4. Reduced-motion spring clamp (omega >= 60, zeta >= 1.0).
        motion.setReducedMotion(true);
        const PhosphorAnimation::Profile reducedProf =
            motion.resolveProfile(PhosphorAnimation::ProfilePaths::WindowOpen, 200);
        const auto* clampedSpring = dynamic_cast<const PhosphorAnimation::Spring*>(reducedProf.curve.get());
        QVERIFY(clampedSpring != nullptr);
        QVERIFY(clampedSpring->omega >= 60.0);
        QVERIFY(clampedSpring->zeta >= 1.0);
        motion.setReducedMotion(false);

        // 5. ShaderProfileTree + ShaderPresetStore + StaggerTimer immediate mode.
        PhosphorAnimationShaders::ShaderProfile shProf;
        shProf.effectId = QStringLiteral("broken-glass");
        motion.shaderProfileTree().setOverride(PhosphorAnimation::ProfilePaths::WindowClose, shProf);
        const auto resolvedSh = motion.resolveShaderProfile(PhosphorAnimation::ProfilePaths::WindowClose);
        QCOMPARE(resolvedSh.effectId.value_or(QString{}), QStringLiteral("broken-glass"));

        QTemporaryDir presetDir;
        QVERIFY(presetDir.isValid());
        const QString animPresetDir =
            PhosphorShaders::userPresetDirectory(presetDir.path(), PhosphorShaders::ShaderFamily::Animation);
        QVERIFY(QDir().mkpath(animPresetDir));
        PhosphorShaders::ShaderPreset testPreset;
        testPreset.id = QStringLiteral("crisp-glass");
        testPreset.name = QStringLiteral("Crisp Glass");
        testPreset.packId = QStringLiteral("broken-glass");
        testPreset.params.insert(QStringLiteral("shards"), 12);
        QVERIFY(writeFileText(animPresetDir + QStringLiteral("/crisp-glass.json"),
                              QString::fromUtf8(QJsonDocument(testPreset.toJson()).toJson(QJsonDocument::Compact))));
        motion.presetStore().load(presetDir.path(), {PhosphorShaders::ShaderFamily::Animation});
        const auto loadedPresets = motion.presetStore().registry().presetsFor(PhosphorShaders::ShaderFamily::Animation,
                                                                              QStringLiteral("broken-glass"));
        QCOMPARE(loadedPresets.size(), 1);
        QCOMPARE(loadedPresets.front().id, QStringLiteral("crisp-glass"));
        QCOMPARE(loadedPresets.front().params.value(QStringLiteral("shards")).toInt(), 12);

        int staggerSum = 0;
        bool staggerDone = false;
        motion.runStaggered(
            4, PhosphorAnimation::SequenceMode::AllAtOnce, 0,
            [&staggerSum](int idx) {
                staggerSum += idx + 1;
            },
            [&staggerDone]() {
                staggerDone = true;
            });
        QCOMPARE(staggerSum, 10);
        QVERIFY(staggerDone);

        // 6. Compositor effect track driven through MotionHooks cleans up automatically on settle.
        EffectsConfig cfg = comp.effectsConfig();
        cfg.animationsEnabled = true;
        cfg.windowAnimMs = 180;
        comp.setEffectsConfig(cfg);
        const ViewId vid =
            comp.createXwaylandView(SurfaceId{}, RectI{20, 20, 120, 80}, "MotionWin", "org.example.m", ViewSizeHints{});
        QVERIFY(vid.isValid());
        comp.setXwaylandViewMapped(vid, true);
        comp.startViewTransform2D(vid, 0.9f, 0.9f, 0.0f, 180);
        QVERIFY(motion.activeTrackCount() >= 1u);
        const std::uint64_t t0 = comp.currentMonotonicNs();
        for (int step = 1; step <= 80 && comp.hasActiveEffects(); ++step) {
            (void)comp.advanceEffects(t0 + static_cast<std::uint64_t>(step) * 16'000'000ULL);
        }
        QVERIFY(!comp.hasActiveEffects());
        QCOMPARE(motion.activeTrackCount(), std::size_t{0});

        // 7. Hot-unplugging the output of an active track rebinds onto the fallback clock and settles cleanly.
        comp.startViewTransform2D(vid, 0.85f, 0.85f, 0.0f, 180);
        QVERIFY(motion.activeTrackCount() >= 1u);
        comp.removeOutput(out60);
        QVERIFY(motion.outputClock(out60) == nullptr);
        const std::uint64_t tUnplug = comp.currentMonotonicNs();
        for (int step = 1; step <= 80 && comp.hasActiveEffects(); ++step) {
            (void)comp.advanceEffects(tUnplug + static_cast<std::uint64_t>(step) * 16'000'000ULL);
        }
        QVERIFY(!comp.hasActiveEffects());
        QCOMPARE(motion.activeTrackCount(), std::size_t{0});
    }

    void zeroSteadyStateFrameArenaAllocationsAt200Windows()
    {
        ScopedTestEnv env;
        QVERIFY(env.dir.isValid());

        Compositor comp;
        QVERIFY(comp.init(std::make_unique<HeadlessBackend>(std::vector<OutputSpec>{makeOutputSpec(1920, 1080)}),
                          "phosphor-p12-200win"));
        QCOMPARE(comp.outputs().size(), std::size_t{1});
        const OutputId outId = comp.outputs().ids().front();

        for (int i = 0; i < 200; ++i) {
            const std::int32_t x = (i % 20) * 90;
            const std::int32_t y = (i / 20) * 90;
            const ViewId vid =
                comp.createXwaylandView(SurfaceId{}, RectI{x, y, 80, 80}, "Win", "org.example.bench", ViewSizeHints{});
            QVERIFY(vid.isValid());
            comp.setXwaylandViewMapped(vid, true);
        }

        // Single FrameArena backed by CountingMemoryResource: steady-state planning makes 0 heap allocations.
        CountingMemoryResource upstream;
        FrameArena frameArena(FrameArena::DefaultSlabBytes, &upstream);
        OutputDamageRing::DamageList fullDmg;
        fullDmg.add(RectI{0, 0, 1920, 1080});

        for (int frame = 0; frame < 3; ++frame) {
            frameArena.reset();
            OutputFramePlan plan(frameArena.resource());
            plan.customShaderDraws.reserve(256);
            buildOutputFramePlan(comp, outId, fullDmg, SoftwareCursorState{}, DebugRenderMode::None,
                                 comp.backgroundColor(), frameArena, plan);
            for (int i = 0; i < 200; ++i) {
                CustomShaderDrawData cd;
                cd.programId = 1;
                cd.gridSubdivisions = 1;
                const auto idx = static_cast<std::int32_t>(plan.customShaderDraws.size());
                plan.customShaderDraws.push_back(cd);
                QuadDrawItem item;
                item.op = DrawOpKind::CustomShaderQuad;
                item.dstPixels = RectI{(i % 20) * 90, (i / 20) * 90, 80, 80};
                item.customShaderIndex = idx;
                plan.draws.push_back(item);
            }
            QCOMPARE(plan.customShaderDraws.size(), std::size_t{200});
        }
        QCOMPARE(upstream.upstreamAllocations, 0);
        comp.shutdown();
    }
};

int main(int argc, char** argv)
{
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("phosphor"));
    QGuiApplication app(argc, argv);
    Phase12CustomShadersTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_phase12_custom_shaders.moc"

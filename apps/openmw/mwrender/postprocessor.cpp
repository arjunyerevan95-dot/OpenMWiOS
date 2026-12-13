#include "postprocessor.hpp"

#ifdef OMW_IOS_FRAMEWARP
#include "camera.hpp"
#include <components/sdlutil/sdlinputwrapper.hpp>
#include <SDL_hints.h>
#include <SDL_timer.h>
namespace FW = OpenMWIOS::FrameWarp;
#endif

#include <SDL_opengl_glext.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

#include <osg/Texture1D>
#include <osg/Texture2D>
#include <osg/Texture2DArray>
#include <osg/Texture2DMultisample>
#include <osg/Texture3D>

#include <components/files/conversion.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/color.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/nodecallback.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/stereo/multiview.hpp>
#include <components/stereo/stereomanager.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/windowmanager.hpp"

#include "../mwgui/postprocessorhud.hpp"

#include "distortion.hpp"
#include "opaqueblit.hpp"
#include "pingpongcull.hpp"
#include "renderbin.hpp"
#include "renderingmanager.hpp"
#include "sky.hpp"
#include "transparentpass.hpp"
#include "vismask.hpp"
#include "water.hpp"
#include "waterawaretransparentbin.hpp"

namespace
{
    struct ResizedCallback : osg::GraphicsContext::ResizedCallback
    {
        ResizedCallback(MWRender::PostProcessor* postProcessor)
            : mPostProcessor(postProcessor)
        {
        }

        void resizedImplementation(osg::GraphicsContext* gc, int x, int y, int width, int height) override
        {
            gc->resizedImplementation(x, y, width, height);

            mPostProcessor->setRenderTargetSize(width, height);
            mPostProcessor->resize();
        }

        MWRender::PostProcessor* mPostProcessor;
    };

    class HUDCullCallback : public SceneUtil::NodeCallback<HUDCullCallback, osg::Camera*, osgUtil::CullVisitor*>
    {
    public:
        void operator()(osg::Camera* camera, osgUtil::CullVisitor* cv)
        {
            osg::ref_ptr<osg::StateSet> stateset = new osg::StateSet;
            auto& sm = Stereo::Manager::instance();
            auto* fullViewport = camera->getViewport();
            if (sm.getEye(cv) == Stereo::Eye::Left)
                stateset->setAttributeAndModes(
                    new osg::Viewport(0, 0, fullViewport->width() / 2, fullViewport->height()));
            if (sm.getEye(cv) == Stereo::Eye::Right)
                stateset->setAttributeAndModes(
                    new osg::Viewport(fullViewport->width() / 2, 0, fullViewport->width() / 2, fullViewport->height()));

            cv->pushStateSet(stateset);
            traverse(camera, cv);
            cv->popStateSet();
        }
    };

    enum class Usage
    {
        RENDER_BUFFER,
        TEXTURE,
    };

    static osg::FrameBufferAttachment createFrameBufferAttachmentFromTemplate(
        Usage usage, int width, int height, osg::Texture* textureTemplate, int samples)
    {
        if (usage == Usage::RENDER_BUFFER && !Stereo::getMultiview())
        {
            osg::ref_ptr<osg::RenderBuffer> attachment
                = new osg::RenderBuffer(width, height, textureTemplate->getInternalFormat(), samples);
            return osg::FrameBufferAttachment(attachment);
        }

        auto texture = Stereo::createMultiviewCompatibleTexture(width, height, samples);
        texture->setSourceFormat(textureTemplate->getSourceFormat());
        texture->setSourceType(textureTemplate->getSourceType());
        texture->setInternalFormat(textureTemplate->getInternalFormat());
        texture->setFilter(osg::Texture2D::MIN_FILTER, textureTemplate->getFilter(osg::Texture2D::MIN_FILTER));
        texture->setFilter(osg::Texture2D::MAG_FILTER, textureTemplate->getFilter(osg::Texture2D::MAG_FILTER));
        texture->setWrap(osg::Texture::WRAP_S, textureTemplate->getWrap(osg::Texture2D::WRAP_S));
        texture->setWrap(osg::Texture::WRAP_T, textureTemplate->getWrap(osg::Texture2D::WRAP_T));

        return Stereo::createMultiviewCompatibleAttachment(texture);
    }

    constexpr float DistortionRatio = 0.25;
}

#ifdef OMW_IOS_FRAMEWARP
namespace OpenMWIOS::FrameWarp
{
    bool Trial::bindContext()
    {
        const auto ctx = SDL_GL_GetCurrentContext();
        if (!ctx)
            return false;
        if (ctx != context)
        {
            // Sync handles belong to their creating context. Destruction retires its objects.
            context = ctx;
            shader = nullptr;
            linked = false;
            reader = nullptr;
            history.reset();
            fence = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            poll = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            dispose = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            clearColor = reinterpret_cast<PFNGLCLEARBUFFERFVPROC>(SDL_GL_GetProcAddress("glClearBufferfv"));
        }
        return fence && poll && dispose && clearColor;
    }

    bool Trial::retired()
    {
        if (!reader || context != SDL_GL_GetCurrentContext())
            return false;
        const GLenum result = poll(reader, 0, 0);
        if (result != GL_ALREADY_SIGNALED && result != GL_CONDITION_SATISFIED)
            return false;
        dispose(reader);
        reader = nullptr;
        return true;
    }

    void Trial::markReader()
    {
        // A fence after the last read subsumes all previous work on this context.
        // No wait, flush, CPU copy or second presenter here. SDL owns the flush and swap.
        if (reader)
            dispose(reader);
        reader = fence(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }

    Sample Trial::lateSample() const
    {
        const auto& src = plan.repeat ? history.source() : current;
        const bool live = epoch.load() == current.generation && touchActive.load()
            && requested.load() == current.mode && seconds() - src.time <= 0.065;
        if (!live)
            return { project(src.axes, src.axes, src.lens), false, true };
        float x = 0, y = 0;
        const bool ok = current.mode != Mode::Look || (input && input->peekRelativeMotion(x, y));
        const auto latest = ok && (x != 0 || y != 0) ? pose.pending(x * gainX, y * gainY) : current.axes;
        return sample(src, current, latest, ok);
    }

    void Trial::report()
    {
        const double now = seconds();
        if (reporting != current.mode || started == 0 || now - started > 2.5)
        {
            reporting = current.mode;
            counts = {};
            started = now;
            tickHz = worldHz = correctedHz = bypassHz = 0u;
        }
        counts.record(plan, last, lastWorldCull.load() == current.tick);
        const double elapsed = now - started;
        if (elapsed < 1.0)
            return;
        const auto rate = [elapsed](unsigned n) { return static_cast<unsigned>(std::lround(n / elapsed)); };
        tickHz = rate(counts.ticks);
        worldHz = rate(counts.worlds);
        correctedHz = rate(counts.corrections);
        bypassHz = rate(counts.bypasses);
        Log(Debug::Info) << "OMW-FW-01 mode=" << static_cast<unsigned>(reporting) << " dt=" << elapsed
            << " ticks=" << counts.ticks << " fresh=" << counts.worlds << " repeats=" << counts.repeats
            << " corrected=" << counts.corrections << " fallbacks=" << counts.fallbacks
            << " bypass=" << counts.bypasses << " view=" << current.lens.width << "x" << current.lens.height
            << " fovy=" << 2 * std::atan(current.lens.y) * 57.295779513
            << " gaps=" << counts.gaps << " cuts=" << counts.cuts << " coverage=" << counts.coverage
            << " missing=" << counts.missing << " lateFallback=" << counts.late
            << " displayIntervals=unavailable";
        counts = {};
        started = now;
    }
}
#endif

namespace MWRender
{
    PostProcessor::PostProcessor(
        RenderingManager& rendering, osgViewer::Viewer* viewer, osg::Group* rootNode, const VFS::Manager* vfs)
        : osg::Group()
        , mRootNode(rootNode)
        , mHUDCamera(new osg::Camera)
        , mRendering(rendering)
        , mViewer(viewer)
        , mVFS(vfs)
        , mUsePostProcessing(Settings::postProcessing().mEnabled)
        , mSamples(Settings::video().mAntialiasing)
        , mPingPongCull(new PingPongCull(this))
        , mDistortionCallback(new DistortionCallback)
    {
        auto& shaderManager = mRendering.getResourceSystem()->getSceneManager()->getShaderManager();

        std::shared_ptr<LuminanceCalculator> luminanceCalculator = std::make_shared<LuminanceCalculator>(shaderManager);

        for (auto& canvas : mCanvases)
            canvas = new PingPongCanvas(shaderManager, luminanceCalculator);

        mHUDCamera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
        mHUDCamera->setRenderOrder(osg::Camera::POST_RENDER);
        mHUDCamera->setClearColor(osg::Vec4(0.45f, 0.45f, 0.14f, 1.f));
        mHUDCamera->setClearMask(0);
        mHUDCamera->setProjectionMatrix(osg::Matrix::ortho2D(0, 1, 0, 1));
        mHUDCamera->setAllowEventFocus(false);
        mHUDCamera->setViewport(0, 0, mWidth, mHeight);
        mHUDCamera->setNodeMask(Mask_RenderToTexture);
        mHUDCamera->getOrCreateStateSet()->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
        mHUDCamera->addChild(mCanvases[0]);
        mHUDCamera->addChild(mCanvases[1]);
        mHUDCamera->setCullCallback(new HUDCullCallback);
        mViewer->getCamera()->addCullCallback(mPingPongCull);

        // resolves the multisampled depth buffer and optionally draws an additional depth postpass
        mTransparentDepthPostPass
            = new TransparentDepthBinCallback(mRendering.getResourceSystem()->getSceneManager()->getShaderManager(),
                Settings::postProcessing().mTransparentPostpass);
        mOpaqueColorResolve = new OpaqueColorBinCallback;
        osg::ref_ptr<osgUtil::RenderBin> opaqueResolveBin
            = new osgUtil::RenderBin(osgUtil::RenderBin::SORT_FRONT_TO_BACK);
        opaqueResolveBin->setDrawCallback(mOpaqueColorResolve);
        osgUtil::RenderBin::addRenderBinPrototype("OpaqueResolve", opaqueResolveBin);

        osg::ref_ptr<osg::Node> opaqueResolveNode = new osg::Node;
        opaqueResolveNode->setCullingActive(false);
        opaqueResolveNode->getOrCreateStateSet()->setRenderBinDetails(RenderBin_OpaqueResolve, "OpaqueResolve");
        rootNode->addChild(opaqueResolveNode);

        osg::ref_ptr<osgUtil::RenderBin> distortionRenderBin
            = new osgUtil::RenderBin(osgUtil::RenderBin::SORT_BACK_TO_FRONT);
        // This is silly to have to do, but if nothing is drawn then the drawcallback is never called and the distortion
        // texture will never be cleared
        osg::ref_ptr<osg::Node> dummyNodeToClear = new osg::Node;
        dummyNodeToClear->setCullingActive(false);
        dummyNodeToClear->getOrCreateStateSet()->setRenderBinDetails(RenderBin_Distortion, "Distortion");
        rootNode->addChild(dummyNodeToClear);
        distortionRenderBin->setDrawCallback(mDistortionCallback);
        distortionRenderBin->getStateSet()->setDefine("DISTORTION", "1", osg::StateAttribute::ON);

        // Give the renderbin access to the opaque depth sampler so it can write its occlusion
        // Distorted geometry is drawn with ALWAYS depth function and depths writes disbled.
        const int unitSoftEffect
            = shaderManager.reserveGlobalTextureUnits(Shader::ShaderManager::Slot::OpaqueDepthTexture);
        distortionRenderBin->getStateSet()->addUniform(new osg::Uniform("opaqueDepthTex", unitSoftEffect));

        osgUtil::RenderBin::addRenderBinPrototype("Distortion", distortionRenderBin);

        auto defines = shaderManager.getGlobalDefines();
        defines["distorionRTRatio"] = std::to_string(DistortionRatio);
        shaderManager.setGlobalDefines(defines);

        createObjectsForFrame(0);
        createObjectsForFrame(1);

        populateTechniqueFiles();

        auto distortion = loadTechnique("internal_distortion");
        distortion->setInternal(true);
        distortion->setLocked(true);
        mInternalTechniques.push_back(std::move(distortion));

        osg::GraphicsContext* gc = viewer->getCamera()->getGraphicsContext();
        osg::GLExtensions* ext = gc->getState()->get<osg::GLExtensions>();

        mWidth = gc->getTraits()->width;
        mHeight = gc->getTraits()->height;

        if (!ext->glDisablei && ext->glDisableIndexedEXT)
            ext->glDisablei = ext->glDisableIndexedEXT;

#ifdef ANDROID
        ext->glDisablei = nullptr;
#endif

        if (ext->glDisablei)
            mNormalsSupported = true;
        else
            Log(Debug::Error) << "'glDisablei' unsupported, pass normals will not be available to shaders.";

        mGLSLVersion = static_cast<int>(ext->glslLanguageVersion * 100);
        mUBO = ext->isUniformBufferObjectSupported && mGLSLVersion >= 330;
        mStateUpdater = new Fx::StateUpdater(mUBO);

        addChild(mHUDCamera);
        addChild(mRootNode);

        mViewer->setSceneData(this);
        mViewer->getCamera()->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        mViewer->getCamera()->getGraphicsContext()->setResizedCallback(new ResizedCallback(this));
        mViewer->getCamera()->setUserData(this);

        setCullCallback(mStateUpdater);

        if (mUsePostProcessing)
            enable();
    }

#ifdef OMW_IOS_FRAMEWARP
    void PostProcessor::setTrialTargets(bool padded)
    {
        if (padded == mTrial.paddedTargets)
            return;
        mTrial.history.reset();
        if (!padded)
        {
            if (mTrial.reader && mTrial.context == SDL_GL_GetCurrentContext())
            {
                mTrial.dispose(mTrial.reader);
                mTrial.reader = nullptr;
            }
            mTrial.scene = nullptr;
            mTrial.foreground = nullptr;
        }
        mTrial.paddedTargets = padded;
        // OSG retains the same opaque texture references. Rebuild both slots together
        // on the single GL stream, before a different camera size can be sampled.
        createObjectsForFrame(0);
        createObjectsForFrame(1);
        mRendering.setScreenRes(renderWidth(), renderHeight());
    }

    void PostProcessor::prepareTrial(bool gameplay, const SDLUtil::InputWrapper& input)
    {
        auto& t = mTrial;
        t.current = {};
        t.current.mode = FW::requested.load();
        t.current.generation = FW::epoch.load();
        t.current.tick = static_cast<unsigned>(frame());
        t.input = &input;
        t.drawn = false;
        t.last = {};
        t.plan = {};
        const bool candidate = t.current.mode != FW::Mode::Stock && gameplay && FW::touchActive.load()
            && !Stereo::getStereo() && !mUsePostProcessing && !mUnderwater && !mSamples
            && Settings::video().mRenderScale == 1.f && Settings::video().mFramerateLimit == 60.f
            && SDL_GetHintBoolean("SDL_UIKIT_EGL_CURRENT_FRAME", SDL_TRUE)
            && mWidth >= 16 && mHeight >= 16 && mWidth <= 8192 && mHeight <= 8192;
        if (candidate && mViewer->getThreadingModel() != osgViewer::ViewerBase::SingleThreaded)
        {
            t.previousThreading = mViewer->getThreadingModel();
            mViewer->setThreadingModel(osgViewer::ViewerBase::SingleThreaded);
            t.changedThreading = true;
        }
        const auto* camera = mViewer->getCamera();
        const auto* view = mRendering.getCamera();
        const auto& p = camera->getProjectionMatrix();
        const auto* vp = camera->getViewport();
        const bool supported = candidate && view && !view->hasForcedRotation()
            && vp && vp->width() == mWidth && vp->height() == mHeight && !mDirty
            && p(2, 0) == 0 && p(2, 1) == 0 && p(2, 3) == -1 && p(3, 3) == 0
            && (camera->getCullMask() & Mask_Scene) && (camera->getCullMask() & Mask_RenderToTexture)
            && (camera->getCullMask() & Mask_GUI);
        auto* gc = mViewer->getCamera()->getGraphicsContext();
        setTrialTargets(supported && gc && gc->getState() && t.bindContext()
            && PingPongCanvas::prepareProgram(t, *gc->getState()));
        if (!candidate && t.changedThreading)
        {
            mViewer->setThreadingModel(t.previousThreading);
            t.changedThreading = false;
        }
    }

    void PostProcessor::startTrialDraw()
    {
        auto& t = mTrial;
        auto& f = t.current;
        const auto* camera = mViewer->getCamera();
        const auto* view = mRendering.getCamera();
        const auto& p = camera->getProjectionMatrix();
        const auto& v = camera->getViewMatrix();
        f.lens = { p(0, 0) > 0 ? 1 / p(0, 0) : 0, p(1, 1) > 0 ? 1 / p(1, 1) : 0, mWidth, mHeight };
        if (f.mode == FW::Mode::Stock)
            return;
        f.axes = { { v(0, 0), v(1, 0), v(2, 0) }, { v(0, 1), v(1, 1), v(2, 1) },
            { -v(0, 2), -v(1, 2), -v(2, 2) } };
        f.eye = f.axes.right * -v(3, 0) + f.axes.up * -v(3, 1) + f.axes.forward * v(3, 2);
        f.time = FW::seconds();
        const auto* vp = camera->getViewport();
        const bool eligible = t.paddedTargets && f.generation == FW::epoch.load() && !mUsePostProcessing
            && !mUnderwater && !mDirty && view && view->getMode() == Camera::Mode::FirstPerson
            && !view->hasForcedRotation() && !view->getQueuedMode() && vp && vp->width() == mWidth
            && vp->height() == mHeight && (camera->getCullMask() & Mask_Scene)
            && (camera->getCullMask() & Mask_RenderToTexture) && (camera->getCullMask() & Mask_GUI)
            && p(2, 0) == 0 && p(2, 1) == 0 && p(2, 3) == -1 && p(3, 3) == 0
            && p(0, 1) == 0 && p(1, 0) == 0 && !Stereo::getStereo();
        const bool retired = eligible && t.retired();
        t.plan = t.history.plan(f, eligible, retired && t.scene.valid());
        if (!t.plan.active)
        {
            setTrialTargets(false);
            t.history.reset();
            return;
        }
        t.pose = { view->getYaw() + view->getExtraYaw(), view->getPitch(),
            view->getRoll() + view->getExtraRoll(), view->getExtraPitch() };
        const float sensitivity = Settings::input().mCameraSensitivity;
        t.gainX = sensitivity * (Settings::input().mInvertXAxis ? -1 : 1) / 256.f;
        t.gainY = sensitivity * (Settings::input().mInvertYAxis ? -1 : 1)
            * Settings::input().mCameraYMultiplier / 256.f;
        if (!t.plan.repeat)
        {
            t.hands = false;
            t.scene = getTexture(Tex_Scene, f.tick % 2);
            t.foreground = getTexture(Tex_Scene_LDR, f.tick % 2);
        }
        mRendering.setTrialProjection(true);
    }

    void PostProcessor::finishTrialDraw()
    {
        auto& t = mTrial;
        if (t.plan.active)
        {
            mRendering.setTrialProjection(false);
            if (!t.drawn)
            {
                t.history.reset();
                t.plan = { false, false, FW::Reason::Missing };
            }
        }
        t.report();
        t.plan = {};
        t.input = nullptr;
    }
#endif

    void PostProcessor::setupTransparentBin(const Water* water)
    {
        mTransparentDepthPostPass->setWater(water);
        osg::ref_ptr<WaterAwareTransparentBin> transparentBin
            = new WaterAwareTransparentBin(mOpaqueColorResolve, water);
        transparentBin->setDrawCallback(mTransparentDepthPostPass);
        osgUtil::RenderBin::addRenderBinPrototype("DepthSortedBin", transparentBin);
    }

    PostProcessor::~PostProcessor()
    {
#ifdef OMW_IOS_FRAMEWARP
        if (mTrial.reader && mTrial.context == SDL_GL_GetCurrentContext())
            mTrial.dispose(mTrial.reader);
#endif
        if (auto* bin = osgUtil::RenderBin::getRenderBinPrototype("DepthSortedBin"))
            bin->setDrawCallback(nullptr);
    }

    void PostProcessor::resize()
    {
#ifdef OMW_IOS_FRAMEWARP
        mTrial.history.reset();
#endif
        mHUDCamera->resize(mWidth, mHeight);
        mViewer->getCamera()->resize(mWidth, mHeight);
        if (Stereo::getStereo())
            Stereo::Manager::instance().screenResolutionChanged();

        size_t frameId = frame() % 2;

        createObjectsForFrame(frameId);

        mRendering.updateProjectionMatrix();
        mRendering.setScreenRes(renderWidth(), renderHeight());

        dirtyTechniques(true);

        mDirty = true;
        mDirtyFrameId = !frameId;
    }

    void PostProcessor::populateTechniqueFiles()
    {
        for (const auto& path : mVFS->getRecursiveDirectoryIterator(Fx::Technique::sSubdir))
        {
            std::string_view fileExt = Misc::getFileExtension(path);
            if (path.parent().parent().empty() && fileExt == Fx::Technique::sExt)
            {
                mTechniqueFiles.emplace(path);
            }
        }
    }

    void PostProcessor::enable()
    {
        mReload = true;
        mUsePostProcessing = true;
    }

    void PostProcessor::disable()
    {
        mUsePostProcessing = false;
        mRendering.getSkyManager()->setSunglare(true);
    }

    void PostProcessor::traverse(osg::NodeVisitor& nv)
    {
        unsigned frameId = nv.getTraversalNumber() % 2;

        if (nv.getVisitorType() == osg::NodeVisitor::CULL_VISITOR)
        {
            cull(frameId, static_cast<osgUtil::CullVisitor*>(&nv));
#ifdef OMW_IOS_FRAMEWARP
            if (mTrial.paddedTargets && mTrial.plan.repeat)
            {
                // Skip the world BEFORE its cull, lighting, shadow and RTT passes.
                // Accept the same canvas and real MyGUI root in their original order.
                mHUDCamera->accept(nv);
                for (unsigned i = 0; i < mRootNode->getNumChildren(); ++i)
                {
                    auto* child = mRootNode->getChild(i);
                    if (child->getNodeMask() == Mask_GUI)
                        child->accept(nv);
                }
                return;
            }
            if (nv.getTraversalMask() & Mask_Scene)
                mTrial.lastWorldCull.store(nv.getTraversalNumber());
#endif
        }
        else if (nv.getVisitorType() == osg::NodeVisitor::UPDATE_VISITOR)
            update(frameId);

        osg::Group::traverse(nv);
    }

    void PostProcessor::cull(unsigned frameId, osgUtil::CullVisitor* cv)
    {
        if (const auto& fbo = getFbo(FBO_Intercept, frameId))
        {
            osgUtil::RenderStage* rs = cv->getRenderStage();
            if (rs && rs->getMultisampleResolveFramebufferObject())
                rs->setMultisampleResolveFramebufferObject(fbo);
        }

#ifdef OMW_IOS_FRAMEWARP
        mCanvases[frameId]->setTrial(mTrial.paddedTargets && mTrial.plan.active ? &mTrial : nullptr);
#endif
        mCanvases[frameId]->setPostProcessing(mUsePostProcessing);
        mCanvases[frameId]->setTextureNormals(mNormals ? getTexture(Tex_Normal, frameId) : nullptr);
        mCanvases[frameId]->setMask(mUnderwater, mExteriorFlag);
        mCanvases[frameId]->setCalculateAvgLum(mHDR);

        mCanvases[frameId]->setTextureScene(getTexture(Tex_Scene, frameId));
        mCanvases[frameId]->setTextureDepth(getTexture(Tex_OpaqueDepth, frameId));
        mCanvases[frameId]->setTextureDistortion(getTexture(Tex_Distortion, frameId));

        mTransparentDepthPostPass->mFbo[frameId] = mFbos[frameId][FBO_Primary];
        mTransparentDepthPostPass->mMsaaFbo[frameId] = mFbos[frameId][FBO_Multisample];
        mTransparentDepthPostPass->mOpaqueFbo[frameId] = mFbos[frameId][FBO_OpaqueDepth];
        mOpaqueColorResolve->mFbo[frameId] = mFbos[frameId][FBO_Primary];
        mOpaqueColorResolve->mMsaaFbo[frameId] = mFbos[frameId][FBO_Multisample];
        mOpaqueColorResolve->mOpaqueFbo[frameId] = mFbos[frameId][FBO_OpaqueDepth];

        mDistortionCallback->setFBO(mFbos[frameId][FBO_Distortion], frameId);
        mDistortionCallback->setOriginalFBO(mFbos[frameId][FBO_Primary], frameId);

        size_t frame = cv->getTraversalNumber();

        // outside stereo the camera's viewport is the window's, the scene renders at the render size (PingPongCull)
        if (Stereo::getStereo())
            mStateUpdater->setResolution(osg::Vec2f(
                static_cast<float>(cv->getViewport()->width()), static_cast<float>(cv->getViewport()->height())));
        else
            mStateUpdater->setResolution(
                osg::Vec2f(static_cast<float>(renderWidth()), static_cast<float>(renderHeight())));

        // per-frame data
        if (frame != mLastFrameNumber)
        {
            mLastFrameNumber = frame;
            auto stamp = cv->getFrameStamp();

            mStateUpdater->setSimulationTime(static_cast<float>(stamp->getSimulationTime()));
            mStateUpdater->setDeltaSimulationTime(static_cast<float>(stamp->getSimulationTime() - mLastSimulationTime));
            // Use a signed int because 'uint' type is not supported in GLSL 120 without extensions
            mStateUpdater->setFrameNumber(static_cast<int>(stamp->getFrameNumber()));
            mLastSimulationTime = stamp->getSimulationTime();

            for (const auto& dispatchNode : mCanvases[frameId]->getPasses())
            {
                for (auto& uniform : dispatchNode.mHandle->getUniformMap())
                {
                    if (uniform->getType().has_value() && !uniform->mSamplerType)
                        if (auto* u = dispatchNode.mRootStateSet->getUniform(uniform->mName))
                            uniform->setUniform(u);
                }
            }
        }
    }

    void PostProcessor::updateLiveReload()
    {
        if (!mEnableLiveReload && !mTriggerShaderReload)
            return;

        mTriggerShaderReload = false; // Done only once

        for (auto& technique : mTechniques)
        {
            if (technique->getStatus() == Fx::Technique::Status::File_Not_exists)
                continue;

            const auto lastWriteTime = mVFS->getLastModified(technique->getFileName());
            const bool isDirty = technique->setLastModificationTime(lastWriteTime);

            if (!isDirty)
                continue;

            // TODO: Temporary workaround to avoid conflicts with external programs saving the file, especially
            // problematic on Windows.
            //       If we move to a file watcher using native APIs this should be removed.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));

            if (technique->compile())
                Log(Debug::Info) << "Reloaded technique : " << technique->getFileName();

            mReload = technique->isValid();
        }
    }

    void PostProcessor::reloadIfRequired()
    {
        if (!mReload)
            return;

        mReload = false;

        loadChain();
        resize();
    }

    void PostProcessor::update(size_t frameId)
    {
#ifdef OMW_IOS_FRAMEWARP
        // Loading screens and video may issue viewer frames outside Engine::frame.
        if (mTrial.paddedTargets && mTrial.current.tick != frame())
            setTrialTargets(false);
#endif
        while (!mQueuedTemplates.empty())
        {
            mTemplates.push_back(std::move(mQueuedTemplates.back()));

            mQueuedTemplates.pop_back();
        }

        updateLiveReload();

        reloadIfRequired();

        mCanvases[frameId]->setNodeMask(~0u);
        mCanvases[!frameId]->setNodeMask(0);

        if (mDirty && mDirtyFrameId == frameId)
        {
            createObjectsForFrame(frameId);

            mDirty = false;
            mCanvases[frameId]->setPasses(Fx::DispatchArray(mTemplateData));
        }

        if ((mNormalsSupported && mNormals != mPrevNormals) || (mPassLights != mPrevPassLights))
        {
            mPrevNormals = mNormals;
            mPrevPassLights = mPassLights;

            mViewer->stopThreading();

            if (mNormalsSupported)
            {
                auto& shaderManager
                    = MWBase::Environment::get().getResourceSystem()->getSceneManager()->getShaderManager();
                auto defines = shaderManager.getGlobalDefines();
                defines["disableNormals"] = mNormals ? "0" : "1";
                shaderManager.setGlobalDefines(defines);
            }

            mRendering.getLightRoot()->setCollectPPLights(mPassLights);
            mStateUpdater->bindPointLights(mPassLights ? mRendering.getLightRoot()->getPPLightsBuffer() : nullptr);
            mStateUpdater->reset();

            mViewer->startThreading();

            createObjectsForFrame(frameId);

            mDirty = true;
            mDirtyFrameId = !frameId;
        }
    }

    void PostProcessor::createObjectsForFrame(size_t frameId)
    {
#ifdef OMW_IOS_FRAMEWARP
        mTrial.history.reset();
#endif
        auto& textures = mTextures[frameId];

        int width = renderWidth();
        int height = renderHeight();

        for (osg::ref_ptr<osg::Texture>& texture : textures)
        {
            if (!texture)
            {
                if (Stereo::getMultiview())
                    texture = new osg::Texture2DArray;
                else
                    texture = new osg::Texture2D;
            }
            Stereo::setMultiviewCompatibleTextureSize(texture, width, height);
            texture->setSourceFormat(GL_RGBA);
            texture->setSourceType(GL_UNSIGNED_BYTE);
            texture->setInternalFormat(GL_RGBA);
            texture->setFilter(osg::Texture2D::MIN_FILTER, osg::Texture::LINEAR);
            texture->setFilter(osg::Texture2D::MAG_FILTER, osg::Texture::LINEAR);
            texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
            texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
            texture->setResizeNonPowerOfTwoHint(false);
            Stereo::setMultiviewCompatibleTextureSize(texture, width, height);
            texture->dirtyTextureObject();
        }

        // f16 normals: u8 isn't quite accurate enough even for opaque objects, but now we also
        //  need to blend terrain normals, and it's additive, so now u8 rounding losses would pile up.
        textures[Tex_Normal]->setSourceFormat(GL_RGB);
        textures[Tex_Normal]->setSourceType(GL_HALF_FLOAT);
        textures[Tex_Normal]->setInternalFormat(GL_RGB16F);

        textures[Tex_Distortion]->setSourceFormat(GL_RGB);
        textures[Tex_Distortion]->setInternalFormat(GL_RGB);

        Stereo::setMultiviewCompatibleTextureSize(textures[Tex_Distortion], static_cast<int>(width * DistortionRatio),
            static_cast<int>(height * DistortionRatio));
        textures[Tex_Distortion]->dirtyTextureObject();

        auto setupDepth = [](osg::Texture* tex) {
            tex->setSourceFormat(GL_DEPTH_STENCIL_EXT);
            tex->setSourceType(SceneUtil::AutoDepth::depthSourceType());
            tex->setInternalFormat(SceneUtil::AutoDepth::depthInternalFormat());
            tex->setFilter(osg::Texture2D::MIN_FILTER, osg::Texture::NEAREST);
            tex->setFilter(osg::Texture2D::MAG_FILTER, osg::Texture::NEAREST);
        };

        setupDepth(textures[Tex_Depth]);
        setupDepth(textures[Tex_OpaqueDepth]);
        textures[Tex_OpaqueDepth]->setName("opaqueTexMap");
        textures[Tex_OpaqueColor]->setName("opaqueTexColorMap");

        auto& fbos = mFbos[frameId];

        fbos[FBO_Primary] = new osg::FrameBufferObject;
        fbos[FBO_Primary]->setAttachment(
            osg::Camera::COLOR_BUFFER0, Stereo::createMultiviewCompatibleAttachment(textures[Tex_Scene]));
        if (mNormals && mNormalsSupported)
            fbos[FBO_Primary]->setAttachment(
                osg::Camera::COLOR_BUFFER1, Stereo::createMultiviewCompatibleAttachment(textures[Tex_Normal]));
        fbos[FBO_Primary]->setAttachment(
            osg::Camera::PACKED_DEPTH_STENCIL_BUFFER, Stereo::createMultiviewCompatibleAttachment(textures[Tex_Depth]));

        fbos[FBO_FirstPerson] = new osg::FrameBufferObject;

        auto fpDepthRb = createFrameBufferAttachmentFromTemplate(
            Usage::RENDER_BUFFER, width, height, textures[Tex_Depth], mSamples);
        fbos[FBO_FirstPerson]->setAttachment(osg::FrameBufferObject::BufferComponent::PACKED_DEPTH_STENCIL_BUFFER,
            osg::FrameBufferAttachment(fpDepthRb));

        if (mSamples > 1)
        {
            fbos[FBO_Multisample] = new osg::FrameBufferObject;
            fbos[FBO_Intercept] = new osg::FrameBufferObject;
            auto colorRB = createFrameBufferAttachmentFromTemplate(
                Usage::RENDER_BUFFER, width, height, textures[Tex_Scene], mSamples);
            if (mNormals && mNormalsSupported)
            {
                auto normalRB = createFrameBufferAttachmentFromTemplate(
                    Usage::RENDER_BUFFER, width, height, textures[Tex_Normal], mSamples);
                fbos[FBO_Multisample]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER1, normalRB);
                fbos[FBO_FirstPerson]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER1, normalRB);
                fbos[FBO_Intercept]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER1,
                    Stereo::createMultiviewCompatibleAttachment(textures[Tex_Normal]));
            }
            auto depthRB = createFrameBufferAttachmentFromTemplate(
                Usage::RENDER_BUFFER, width, height, textures[Tex_Depth], mSamples);
            fbos[FBO_Multisample]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0, colorRB);
            fbos[FBO_Multisample]->setAttachment(
                osg::FrameBufferObject::BufferComponent::PACKED_DEPTH_STENCIL_BUFFER, depthRB);
            fbos[FBO_FirstPerson]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0, colorRB);

            fbos[FBO_Intercept]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0,
                Stereo::createMultiviewCompatibleAttachment(textures[Tex_Scene]));
        }
        else
        {
            TextureIndex firstPerson = Tex_Scene;
#ifdef OMW_IOS_FRAMEWARP
            if (mTrial.paddedTargets)
                firstPerson = Tex_Scene_LDR; // unused RGBA slot, isolated from the immutable world
#endif
            fbos[FBO_FirstPerson]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0,
                Stereo::createMultiviewCompatibleAttachment(textures[firstPerson]));
            if (mNormals && mNormalsSupported)
                fbos[FBO_FirstPerson]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER1,
                    Stereo::createMultiviewCompatibleAttachment(textures[Tex_Normal]));
        }

        fbos[FBO_OpaqueDepth] = new osg::FrameBufferObject;
        fbos[FBO_OpaqueDepth]->setAttachment(osg::FrameBufferObject::BufferComponent::PACKED_DEPTH_STENCIL_BUFFER,
            Stereo::createMultiviewCompatibleAttachment(textures[Tex_OpaqueDepth]));
        fbos[FBO_OpaqueDepth]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0,
            Stereo::createMultiviewCompatibleAttachment(textures[Tex_OpaqueColor]));

        fbos[FBO_Distortion] = new osg::FrameBufferObject;
        fbos[FBO_Distortion]->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0,
            Stereo::createMultiviewCompatibleAttachment(textures[Tex_Distortion]));

        mCanvases[frameId]->dirty();
    }

    void PostProcessor::dirtyTechniques(bool dirtyAttachments)
    {
        size_t frameId = frame() % 2;

        mDirty = true;
        mDirtyFrameId = !frameId;

        mTemplateData = {};

        bool sunglare = true;
        mHDR = false;
        mNormals = false;
        mPassLights = false;

        std::vector<Fx::Types::RenderTarget> attachmentsToDirty;

        for (const auto& technique : mTechniques)
        {
            if (!technique->isValid())
                continue;

            if (technique->getGLSLVersion() > mGLSLVersion)
            {
                Log(Debug::Warning) << "Technique " << technique->getName() << " requires GLSL version "
                                    << technique->getGLSLVersion() << " which is unsupported by your hardware.";
                continue;
            }

            Fx::DispatchNode node;

            node.mFlags = technique->getFlags();

            if (technique->getHDR())
                mHDR = true;

            if (technique->getNormals())
                mNormals = true;

            if (technique->getLights())
                mPassLights = true;

            if (node.mFlags & Fx::Technique::Flag_Disable_SunGlare)
                sunglare = false;

            // required default samplers available to every shader pass
            node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerLastShader", Unit_LastShader));
            node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerLastPass", Unit_LastPass));
            node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerDepth", Unit_Depth));
            node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerDistortion", Unit_Distortion));

            if (mNormals)
                node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerNormals", Unit_Normals));

            if (technique->getHDR())
                node.mRootStateSet->addUniform(new osg::Uniform("omw_EyeAdaptation", Unit_EyeAdaptation));

            node.mRootStateSet->addUniform(new osg::Uniform("omw_SamplerDistortion", Unit_Distortion));

            int texUnit = Unit_NextFree;

            // user-defined samplers
            for (const osg::Texture* texture : technique->getTextures())
            {
                if (const auto* tex1D = dynamic_cast<const osg::Texture1D*>(texture))
                    node.mRootStateSet->setTextureAttribute(texUnit, new osg::Texture1D(*tex1D));
                else if (const auto* tex2D = dynamic_cast<const osg::Texture2D*>(texture))
                    node.mRootStateSet->setTextureAttribute(texUnit, new osg::Texture2D(*tex2D));
                else if (const auto* tex3D = dynamic_cast<const osg::Texture3D*>(texture))
                    node.mRootStateSet->setTextureAttribute(texUnit, new osg::Texture3D(*tex3D));

                node.mRootStateSet->addUniform(new osg::Uniform(texture->getName().c_str(), texUnit++));
            }

            // user-defined uniforms
            for (auto& uniform : technique->getUniformMap())
            {
                if (uniform->mSamplerType)
                    continue;

                if (auto type = uniform->getType())
                    uniform->setUniform(node.mRootStateSet->getOrCreateUniform(
                        uniform->mName, *type, static_cast<unsigned>(uniform->getNumElements())));
            }

            for (const auto& pass : technique->getPasses())
            {
                int subTexUnit = texUnit;
                Fx::DispatchNode::SubPass subPass;

                pass->prepareStateSet(subPass.mStateSet, technique->getName());

                node.mHandle = technique;

                if (!pass->getTarget().empty())
                {
                    // FIXME: https://gitlab.com/OpenMW/openmw/-/work_items/9034
                    std::string target = pass->getTarget();
                    auto& renderTarget = technique->getRenderTargetsMap()[target];
                    subPass.mSize = renderTarget.mSize;
                    subPass.mRenderTexture = renderTarget.mTarget;
                    subPass.mMipMap = renderTarget.mMipMap;

                    const auto [w, h] = renderTarget.mSize.get(renderWidth(), renderHeight());
                    subPass.mStateSet->setAttributeAndModes(new osg::Viewport(0, 0, w, h));

                    if (subPass.mMipMap)
                    {
                        subPass.mRenderTexture->setNumMipmapLevels(osg::Image::computeNumberOfMipmapLevels(w, h));
                    }
                    else
                    {
                        subPass.mRenderTexture->setNumMipmapLevels(0);
                    }
                    subPass.mRenderTexture->setTextureSize(w, h);
                    subPass.mRenderTexture->dirtyTextureObject();

                    subPass.mRenderTarget = new osg::FrameBufferObject;
                    subPass.mRenderTarget->setAttachment(osg::FrameBufferObject::BufferComponent::COLOR_BUFFER0,
                        osg::FrameBufferAttachment(subPass.mRenderTexture));

                    if (std::find_if(attachmentsToDirty.cbegin(), attachmentsToDirty.cend(),
                            [renderTarget](const auto& rt) { return renderTarget.mTarget == rt.mTarget; })
                        == attachmentsToDirty.cend())
                    {
                        attachmentsToDirty.push_back(Fx::Types::RenderTarget(renderTarget));
                    }
                }

                for (const auto& name : pass->getRenderTargets())
                {
                    if (name.empty())
                    {
                        continue;
                    }

                    auto& renderTarget = technique->getRenderTargetsMap()[name];
                    subPass.mStateSet->setTextureAttribute(subTexUnit, renderTarget.mTarget);
                    subPass.mStateSet->addUniform(new osg::Uniform(name.c_str(), subTexUnit));

                    if (std::find_if(attachmentsToDirty.cbegin(), attachmentsToDirty.cend(),
                            [renderTarget](const auto& rt) { return renderTarget.mTarget == rt.mTarget; })
                        == attachmentsToDirty.cend())
                    {
                        attachmentsToDirty.push_back(Fx::Types::RenderTarget(renderTarget));
                    }
                    subTexUnit++;
                }

                node.mPasses.emplace_back(std::move(subPass));
            }

            node.compile();

            mTemplateData.emplace_back(std::move(node));
        }

        mCanvases[frameId]->setPasses(Fx::DispatchArray(mTemplateData));

        if (auto hud = MWBase::Environment::get().getWindowManager()->getPostProcessorHud())
            hud->updateTechniques();

        if (mUsePostProcessing)
            mRendering.getSkyManager()->setSunglare(sunglare);

        if (dirtyAttachments)
            mCanvases[frameId]->setDirtyAttachments(attachmentsToDirty);
    }

    PostProcessor::Status PostProcessor::enableTechnique(
        std::shared_ptr<Fx::Technique> technique, std::optional<int> location)
    {
        if (technique->getLocked() || (location.has_value() && location.value() < 0))
            return Status_Error;

        disableTechnique(technique, false);

        size_t pos = std::min(location.value_or(mTechniques.size()) + mInternalTechniques.size(), mTechniques.size());

        mTechniques.insert(mTechniques.begin() + pos, technique);
        dirtyTechniques(Settings::ShaderManager::get().getMode() == Settings::ShaderManager::Mode::Debug);

        return Status_Toggled;
    }

    PostProcessor::Status PostProcessor::disableTechnique(std::shared_ptr<Fx::Technique> technique, bool dirty)
    {
        if (technique->getLocked())
            return Status_Error;

        auto it = std::find(mTechniques.begin(), mTechniques.end(), technique);
        if (it == std::end(mTechniques))
            return Status_Unchanged;

        mTechniques.erase(it);
        if (dirty)
            dirtyTechniques();

        return Status_Toggled;
    }

    bool PostProcessor::isTechniqueEnabled(const std::shared_ptr<Fx::Technique>& technique) const
    {
        if (auto it = std::find(mTechniques.begin(), mTechniques.end(), technique); it == mTechniques.end())
            return false;

        return technique->isValid();
    }

    std::shared_ptr<Fx::Technique> PostProcessor::loadTechnique(std::string_view name, bool loadNextFrame)
    {
        VFS::Path::Normalized path = Fx::Technique::makeFileName(name);
        return loadTechnique(VFS::Path::NormalizedView(path), loadNextFrame);
    }

    std::shared_ptr<Fx::Technique> PostProcessor::loadTechnique(VFS::Path::NormalizedView path, bool loadNextFrame)
    {
        for (const auto& technique : mTemplates)
            if (technique->getFileName() == path)
                return technique;

        for (const auto& technique : mQueuedTemplates)
            if (technique->getFileName() == path)
                return technique;

        std::string name;
        if (mTechniqueFiles.contains(path))
            name = mVFS->getStem(path);
        else
            name = path.stem();

        auto technique = std::make_shared<Fx::Technique>(*mVFS, *mRendering.getResourceSystem()->getImageManager(),
            path, std::move(name), renderWidth(), renderHeight(), mUBO, mNormalsSupported);

        technique->compile();

        if (technique->getStatus() != Fx::Technique::Status::File_Not_exists)
            technique->setLastModificationTime(mVFS->getLastModified(path));

        if (loadNextFrame)
        {
            mQueuedTemplates.push_back(technique);
            return technique;
        }

        mTemplates.push_back(std::move(technique));

        return mTemplates.back();
    }

    PostProcessor::TechniqueList PostProcessor::getChain()
    {
        return mTechniques;
    }

    void PostProcessor::loadChain()
    {
        mTechniques.clear();

        for (const auto& technique : mInternalTechniques)
        {
            mTechniques.push_back(technique);
        }

        for (const std::string& techniqueName : Settings::postProcessing().mChain.get())
        {
            if (techniqueName.empty())
                continue;

            mTechniques.push_back(loadTechnique(techniqueName));
        }

        dirtyTechniques();
    }

    void PostProcessor::saveChain()
    {
        std::vector<std::string> chain;

        for (const auto& technique : mTechniques)
        {
            if (technique->getDynamic() || technique->getInternal())
                continue;
            chain.push_back(technique->getName());
        }

        Settings::postProcessing().mChain.set(chain);
    }

    void PostProcessor::toggleMode()
    {
        for (auto& technique : mTemplates)
        {
            if (technique->getStatus() == Fx::Technique::Status::File_Not_exists)
                continue;
            technique->compile();
        }

        dirtyTechniques(true);
    }

    void PostProcessor::disableDynamicShaders()
    {
        auto erased = std::erase_if(mTechniques, [](const auto& technique) { return technique->getDynamic(); });

        if (erased)
            dirtyTechniques();
    }

    int PostProcessor::renderWidth() const
    {
        if (Stereo::getStereo())
            return Stereo::Manager::instance().eyeResolution().x();
#ifdef OMW_IOS_FRAMEWARP
        if (mTrial.paddedTargets)
            return FW::padded(mWidth);
#endif
        return std::max(1, static_cast<int>(std::lround(mWidth * Settings::video().mRenderScale)));
    }

    int PostProcessor::renderHeight() const
    {
        if (Stereo::getStereo())
            return Stereo::Manager::instance().eyeResolution().y();
#ifdef OMW_IOS_FRAMEWARP
        if (mTrial.paddedTargets)
            return FW::padded(mHeight);
#endif
        return std::max(1, static_cast<int>(std::lround(mHeight * Settings::video().mRenderScale)));
    }

    void PostProcessor::triggerShaderReload()
    {
        mTriggerShaderReload = true;
    }
}

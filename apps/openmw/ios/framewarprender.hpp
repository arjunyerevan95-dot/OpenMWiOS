#pragma once

#include "framewarp.hpp"

#ifdef OMW_IOS_FRAMEWARP
#include <osg/Matrix>
#include <osg/StateSet>
#include <osg/Texture>
#include <osgViewer/ViewerBase>
#include <SDL_opengl_glext.h>
#include <SDL_video.h>

namespace SDLUtil { class InputWrapper; }

namespace OpenMWIOS::FrameWarp
{
    // Single viewer, one current GL context. Never transfer a texture to another queue.
    struct Trial
    {
        History history;
        Frame current;
        Plan plan;
        Pose pose;
        Sample last;
        const SDLUtil::InputWrapper* input = nullptr;
        double gainX = 0, gainY = 0;
        bool paddedTargets = false, hands = false, drawn = false, changedThreading = false;
        osgViewer::ViewerBase::ThreadingModel previousThreading = osgViewer::ViewerBase::SingleThreaded;
        osg::Matrix visible;
        osg::Matrixf visibleUniform;
        osg::ref_ptr<osg::Texture> scene, foreground;
        osg::ref_ptr<osg::StateSet> shader;
        bool linked = false;
        std::atomic<unsigned> lastWorldCull{ ~0u };
        Counts counts;
        double started = 0;
        Mode reporting = Mode::Stock;
        SDL_GLContext context = nullptr;
        GLsync reader = nullptr;
        PFNGLFENCESYNCPROC fence = nullptr;
        PFNGLCLIENTWAITSYNCPROC poll = nullptr;
        PFNGLDELETESYNCPROC dispose = nullptr;
        PFNGLCLEARBUFFERFVPROC clearColor = nullptr;

        bool bindContext();
        bool retired();
        void markReader();
        void report();
        Sample lateSample() const;
    };
}
#endif

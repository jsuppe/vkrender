#include <cerrno>
#include <algorithm>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "log.h"
#include "vk_context.h"
#ifdef _WIN32
#include "win_service.h"
#else
#include "wayland_compositor.h"
#endif

// vkrenderer --serve [name] (Windows) | --wayland [socket] (Linux)
//            [--headless N [--dump out.ppm]] [--scene-output channel]...
//   --headless -1 with --serve: ENDLESS windowless service - the appliance's
//   vcam-only mode, where the composite exists only for the virtual camera.
//
// The compositor front door: producers attach as FrameLink channels (Windows
// --serve) or Wayland clients (Linux --wayland). Android has its own entry
// point (android_main.cpp). The original vkdecoder pipe client (one RTSP
// decoder process feeding this one over a named pipe / Unix socket) was retired
// for 1.0; vkr_rtsp is its FrameLink replacement.
//
// --headless renders offscreen without any window system (for CI / SSH-only
// machines), waits for N video frames, writes the last one as a PPM, exits.

namespace {

std::string exeDir() {
#ifdef _WIN32
    char buf[512];
    GetModuleFileNameA(nullptr, buf, sizeof(buf));
#else
    char buf[512];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = 0;
#endif
    std::string path(buf);
    size_t pos = path.find_last_of("\\/");
    return pos == std::string::npos ? "." : path.substr(0, pos);
}
} // namespace

int main(int argc, char** argv) {
    bool avExitOnEnd=false;
    av::PlaybackOptions avOptions;avOptions.externalVideo=true;
    std::string serveName = "vkrender";
    std::vector<std::string> sceneOutputs;
    std::string dumpPath = "headless.ppm";
    bool waylandMode = false;
    bool serveMode = false;
    int controlPort = 8875; // M42 moderation API (0 = off)
    std::string waylandSocket = "vkrender-0";
    int headlessFrames = 0; // 0 = windowed mode
    std::vector<vkr::WindowSpec> windowSpecs; // M15: --window WxH+X+Y (repeatable)
    bool windowed = false; // keep a normal window instead of filling every display
    bool panel = true;     // on-screen controls
    int defaultBezel = 0;                     // M29: --bezel applies to all panels
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--scene-output") && i + 1 < argc) {
            std::string name=argv[++i];
            if(name.empty() || sceneOutputs.size()>=8 || std::find(sceneOutputs.begin(),sceneOutputs.end(),name)!=sceneOutputs.end()){fprintf(stderr,"scene output must be unique, nonempty (max 8)\n");return 1;}
            sceneOutputs.push_back(name);
        }
        else if (!strcmp(argv[i], "--av-exit-on-end")) avExitOnEnd=true;
        else if (!strcmp(argv[i], "--av-session") && i+1<argc) avOptions.session=argv[++i];
        else if (!strcmp(argv[i], "--av-plugin") && i+1<argc) avOptions.plugin=argv[++i];
        else if (!strcmp(argv[i], "--av-audio-sink") && i+1<argc) avOptions.audioSink=argv[++i];
        else if (!strcmp(argv[i], "--av-clock") && i+1<argc) {
            const std::string policy=argv[++i];
            if(policy!="audio" && policy!="producer"){fprintf(stderr,"--av-clock must be audio or producer\n");return 1;}
            avOptions.clockPolicy=policy=="producer" ? av::PlaybackClockPolicy::ProducerMapped : av::PlaybackClockPolicy::AudioPreferred;
        }
        else if (!strcmp(argv[i], "--av-media-run-ms") && i+1<argc) {
            const char* value=argv[++i];char* end=nullptr;errno=0;
            const auto n=std::strtoul(value,&end,10);
            if(!*value || std::strspn(value,"0123456789")!=std::strlen(value) || !end || *end || errno || !n || n>300000){fprintf(stderr,"--av-media-run-ms must be 1..300000\n");return 1;}
            avOptions.mediaRunMs=static_cast<unsigned>(n);
        }
        else if (!strcmp(argv[i], "--av-format") && i+1<argc) avOptions.format=argv[++i];
        else if ((!strcmp(argv[i],"--av-width") || !strcmp(argv[i],"--av-height") ||
                  !strcmp(argv[i],"--av-fps") || !strcmp(argv[i],"--av-rate") ||
                  !strcmp(argv[i],"--av-channels") || !strcmp(argv[i],"--av-timeout-ms") || !strcmp(argv[i],"--av-latency-ms")) && i+1<argc) {
            std::string option=argv[i];char* end=nullptr;
            unsigned long n=std::strtoul(argv[++i],&end,10);
            // Zero is a valid explicit playback latency, not a valid geometry,
            // rate or timeout. Keep the default and all other numeric bounds.
            if(!end || end==argv[i] || *end || (!n && option!="--av-latency-ms") || n>192000){fprintf(stderr,"invalid A/V numeric option\n");return 1;}
            if(option=="--av-width")avOptions.width=n;
            else if(option=="--av-height")avOptions.height=n;
            else if(option=="--av-fps")avOptions.fps=n;
            else if(option=="--av-rate")avOptions.rate=n;
            else if(option=="--av-channels")avOptions.channels=n;
            else if(option=="--av-timeout-ms"){if(n<100 || n>60000){fprintf(stderr,"--av-timeout-ms must be 100..60000\n");return 1;}avOptions.timeoutMs=n;}
            else {if(n>2000){fprintf(stderr,"--av-latency-ms must be 0..2000\n");return 1;}avOptions.latencyMs=n;}
        }
        else if (!strcmp(argv[i], "--control-port") && i + 1 < argc)
            controlPort = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) dumpPath = argv[++i];
        else if (!strcmp(argv[i], "--headless") && i + 1 < argc) headlessFrames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--wayland")) {
            waylandMode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') waylandSocket = argv[++i];
        } else if (!strcmp(argv[i], "--serve")) {
            serveMode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') serveName = argv[++i];
        } else if (!strcmp(argv[i], "--window") && i + 1 < argc) {
            vkr::WindowSpec spec;
            // WxH+X+Y[:bezel] - the rect is this panel's PHYSICAL place on the
            // wall, so for real multi-display the config supplies each screen's
            // position relative to the others and the gaps between them are the
            // bezels. :bezel is how much of this panel's own edge its frame
            // hides. See docs/MULTIDISPLAY.md.
            if (sscanf(argv[++i], "%dx%d+%d+%d:%d", &spec.width, &spec.height, &spec.x,
                       &spec.y, &spec.bezel) < 2 ||
                spec.width <= 0 || spec.height <= 0 || spec.bezel < 0) {
                fprintf(stderr, "bad --window (want WxH+X+Y[:bezel], e.g. 1920x1080+0+0:24)\n");
                return 1;
            }
            windowSpecs.push_back(spec);
        } else if (!strcmp(argv[i], "--windowed")) {
            windowed = true;
        } else if (!strcmp(argv[i], "--no-panel")) {
            panel = false;
        } else if (!strcmp(argv[i], "--bezel") && i + 1 < argc) {
            // Uniform bezel applied to every window given so far AND to any
            // that follow - the common case is one wall of identical panels.
            int b = atoi(argv[++i]);
            if (b < 0) { fprintf(stderr, "bad --bezel\n"); return 1; }
            defaultBezel = b;
            for (auto& s : windowSpecs) s.bezel = b;
        } else {
            fprintf(stderr,
                    "usage: vkrenderer [--av-session PRIVATE_DIR --av-plugin PATH --av-format BGRA|NV12 --av-audio-sink SINK --av-clock audio|producer --av-timeout-ms N --av-media-run-ms N --av-exit-on-end] "
                    "[--wayland [socket]] [--serve [pipe]] [--scene-output channel (repeatable)] "
                    "[--window WxH+X+Y[:bezel]]... [--bezel px] [--windowed] [--no-panel] "
                    "[--headless N [--dump out.ppm]]\n");
            return 1;
        }
    }
    // Fill every display unless the caller placed windows or asked not to.
    const bool fullscreen = windowSpecs.empty() && !windowed && headlessFrames == 0;
    // --bezel given before any --window still applies to them all.
    if (defaultBezel > 0)
        for (auto& s : windowSpecs)
            if (s.bezel == 0) s.bezel = defaultBezel;
#ifdef _WIN32
    if (waylandMode) {
        fprintf(stderr, "--wayland is Linux-only\n");
        return 1;
    }
    if (!avOptions.session.empty() && !serveMode && !waylandMode){fprintf(stderr,"A/V requires --serve or --wayland\n");return 1;}
    if (serveMode) {
        vkr::WinServeOptions sopts;
        sopts.avOptions=avOptions;sopts.avExitOnEnd=avExitOnEnd;
        sopts.pipeName = serveName;
        sopts.sceneOutputs = sceneOutputs;
        sopts.headlessFrames = headlessFrames;
        sopts.controlPort = controlPort;
        sopts.dumpPath = dumpPath;
        sopts.shaderDir = exeDir() + "/shaders";
        sopts.windows = windowSpecs;
        sopts.fullscreen = fullscreen;
        sopts.bezel = defaultBezel;
        sopts.panel = panel;
        return vkr::runWinService(sopts);
    }
#else
    if (serveMode) {
        fprintf(stderr, "--serve is Windows-only (use --wayland here)\n");
        return 1;
    }
    if (waylandMode) {
        vkr::WaylandOptions wopts;
        wopts.avOptions=avOptions;wopts.avExitOnEnd=avExitOnEnd;
        wopts.socketName = waylandSocket;
        wopts.controlPort = controlPort;
        wopts.sceneOutputs = sceneOutputs;
        wopts.headlessFrames = headlessFrames;
        wopts.dumpPath = dumpPath;
        wopts.shaderDir = exeDir() + "/shaders";
        wopts.windows = windowSpecs;
        wopts.fullscreen = fullscreen;
        wopts.bezel = defaultBezel;
        wopts.panel = panel;
        return vkr::runWaylandCompositor(wopts);
    }
#endif
#ifdef _WIN32
    const char* mode = "--serve [name]";
#else
    const char* mode = "--wayland [socket]";
#endif
    fprintf(stderr, "vkrenderer: give %s (the vkdecoder pipe client was retired in 1.0)\n", mode);
    return 1;
}

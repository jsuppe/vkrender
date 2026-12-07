#include <deque>
#include "av_input.h"
#include "moderation.h"
#include "perf_trace.h"
// M14/M15: Windows renderer service - see win_service.h for the architecture.
//
// The service allocates each client's ring with D3D11 (shared NT-handle BGRA
// textures + a shared ready/consumed fence pair - the exact M2 machinery,
// ownership inverted), imports everything into Vulkan through the proven M3
// paths, and hands the streams to the SceneHost (M15: multi-window spanning,
// layouts, controls). Per-client fence waits/signals ride the host's frame
// submit as extras.

#ifdef _WIN32

#include "win_service.h"
#include "nv12_output.h"
#include "portable_input.h"
#include "headless_pacer.h"

// M35: the scene view now goes out over framelink (docs/FRAMELINK.md)
// instead of the M24 consumer protocol - the CONSUMER owns the ring.
#include "framelink.h"
#include "framelink_d3d11.h"

// M42: the moderation API (control_api.h) and the state it drives.
#include "control_api.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <d3d11_4.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <volk.h>

#include "dump_util.h"
#include "external_video_image.h"
#include "protocol.h"
#include "log.h"
#include "scene_host.h"
#include "video_pass.h"
#include "vk_context.h"

using Microsoft::WRL::ComPtr;

namespace vkr {
namespace {

int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// M35: the scene view, published over framelink. Was `Consumer`: the renderer
// allocated the ring and handed it out, which is backwards from every other
// platform - Android's Surface belongs to whoever consumes it. Now the camera
// (or any consumer) creates the channel and we attach as a producer.
//
// We composite with VULKAN, so we cannot use flSubmit: it signals from
// framelink's D3D11 context, which orders nothing against our writes. We import
// the channel's ready fence as a timeline semaphore and signal it inside our own
// frame submit - flBeginSubmit/flEndSubmit exist for exactly this.
struct SceneOut {
    std::string name;
    flFormat format = FL_FORMAT_BGRA8;
    uint64_t convertValue=0;
    Nv12Output converters[FL_MAX_POOL_SIZE];
    flChannel* channel = nullptr;
    uint32_t width = 0, height = 0, poolSize = 0;
    VkImage images[FL_MAX_POOL_SIZE] = {};        // imported per slot, cached
    VkDeviceMemory memories[FL_MAX_POOL_SIZE] = {};
    VkSemaphore readySem = VK_NULL_HANDLE;           // we signal, consumer waits
    int pendingSlot = -1;                            // blit recorded this frame
    flImage* pendingImage = nullptr;                 // the acquired buffer's image
    uint64_t pendingValue = 0;
    int64_t nextRetryNs = 0;                         // the consumer may not exist yet
};

// M38: an INPUT channel - the receiver side of the migration
// (docs/MIGRATION.md). The renderer pre-creates kInSlots of these and
// receivers attach as framelink producers, walking the list on FL_BUSY. A
// producer cannot create a channel, deliberately, so somebody has to have
// created them first; slot channels are how, and it is the model the Android
// service already ships (acquireInputSurfaceSlot).
//
// FL_GPU_SYNC because we composite with Vulkan: blocking the render thread on
// a ready fence twelve times a frame is precisely the latency this migration
// is not allowed to add. We wait and signal both fences inside our own submit
// instead, exactly as the client rings do.
struct SlotIn {
    std::deque<flFrame> pending;
    SceneHost::TraceFrame traceSlots[FL_MAX_POOL_SIZE]{};
    flChannel* channel = nullptr;
    std::string name;
    uint32_t uid = 0;        // scene stream id; stable for the slot's lifetime
    uint64_t generation = 0; // which ring we imported - see flChannelInfo
    uint32_t width = 0, height = 0;
    VkSemaphore readySem = VK_NULL_HANDLE, consumedSem = VK_NULL_HANDLE;
    bool imported[FL_MAX_POOL_SIZE] = {}; // ring slot -> already in the pool
    int64_t currentSlot = -1;                // pool key, or -1
    uint64_t currentReady = 0;
    uint64_t lastConsumedSignal = 0;
    uint64_t pendingConsumed = 0; // 0 = nothing to signal this frame
    // FrameLink 1.0 decision 3: the current frame's ready fence has been seen
    // at or past currentReady with a real value, i.e. while its producer lived.
    bool currentConfirmed = false;
    bool departing = false;
    int64_t departedNs = 0;
};

// Twelve, because that is the fan-in M22 proved and the scene supports.
constexpr uint32_t kInSlots = 12;
static_assert(FL_MAX_POOL_SIZE <= 16, "FrameLink pool keys reserve four slot bits");
static_assert(AvRingBudget::ringSlots <= FL_MAX_POOL_SIZE, "A/V ownership budget exceeds transport capacity");
static_assert(AvRingBudget::priorGpuSlots >= SceneHost::kFramesInFlight,
              "A/V ownership budget must cover older GPU frame contexts");

// M42: what the moderator has decided. Owned and applied by the render loop;
// the control API only queues commands that mutate it.
//
// The interesting part is SELECTION: which of the connected, non-hidden
// streams actually reach the layout each frame. Spotlight wins outright;
// otherwise pinned streams take their seats first and the remainder rotate
// through the leftover seats every rotateSeconds - the carousel that lets a
// room cap the tiles at 4 while every presenter still gets screen time.
using Moderation = ModerationPolicy<kInSlots>;

} // namespace

int runWinService(const WinServeOptions& options) {
    // N > 0: finite verification (wait for N frames, dump, exit; 60 s
    // deadline). N < 0: ENDLESS headless service - the appliance's vcam-only
    // mode, where the scene exists solely as the composite the virtual camera
    // broadcasts and no window is ever created.
    const bool headless = options.headlessFrames != 0;
    const bool finite = options.headlessFrames > 0;

    VkContext vk;
    uint32_t initW = options.windows.empty() ? 1280 : (uint32_t)options.windows[0].width;
    uint32_t initH = options.windows.empty() ? 720 : (uint32_t)options.windows[0].height;
    if (!vk.init(initW, initH, "vkrender service", headless)) return 1;

    VideoPass pass;
    if (!pass.init(vk, options.shaderDir, VideoPass::Geometry::Cube)) return 1;
    ExternalVideoPool pool;

    SceneHost host;
    host.configureDesktop(options.fullscreen, options.bezel, options.panel);
    if (!host.init(vk, options.shaderDir, options.windows)) return 1;

    // M38: no D3D11 device here any more. The service used to keep one to
    // allocate every client's ring; framelink owns that now, and it allocates
    // on the adapter we name below.

    uint32_t nextStreamId = 1;
    bool passBound = false;
    bool passNeedsBind = false;
    uint64_t adoptions = 0;
    // M37 baseline: producer-submit -> renderer-adopt latency, the ONE number
    // the framelink migration must not regress (docs/MIGRATION.md). Producers
    // stamp steady_clock ns into ptsNs; MSVC's steady_clock is QPC-based and
    // shares an epoch across processes, so the subtraction is meaningful.
    // Ignored unless the producer opts in by stamping a plausible value.
    uint64_t hopSamples = 0, hopTotalUs = 0, hopMaxUs = 0;
    int videoFramesSeen = 0;
    int64_t rateWindowStart = nowNs();
    const int64_t headlessDeadline = nowNs() + 60ll * 1000000000ll;
    int exitCode = 0;

    // ---- M38: framelink input slots -------------------------------------
    //
    // Created up front so a receiver has something to attach to. They are
    // cheap while idle: the ring is allocated at a placeholder size and the
    // first producer replaces it with flRequestGeometry, which is the only
    // reason the placeholder can be small.
    std::vector<SlotIn> inSlots(kInSlots);
    const uint32_t kInDefaultW = 640, kInDefaultH = 360, kInPool = 4;

    auto ensurePool = [&]() -> bool {
        if (pool.valid()) return true;
        proto::PoolDescMsg header{};
        header.width = kInDefaultW;
        header.height = kInDefaultH;
        header.format = proto::SharedFormat::BGRA8;
        header.matrix = proto::Matrix::BT709;
        header.range = proto::Range::Full;
        header.poolSize = 0; // dynamic slots
        header.planeCount = 1;
        if (!pool.create(vk, header)) return false;
        passNeedsBind = true;
        return true;
    };

    // Drop everything imported from this slot's current ring. Called when the
    // generation moves, which on Windows means either a reallocation or a new
    // producer - both hand out new shared handles AND a new fence pair.
    const auto traceFrame = [](const char* op, const SlotIn& s, const flFrame& f, int64_t result = 0) {
        if (vkrtrace::enabled())
            vkrtrace::record({op, vkrtrace::clockNs(), 0, vkrtrace::id(s.name.c_str()),
                              f.sequence, f._readyValue, s.generation, f.ptsNs, result});
    };
    auto dropRing = [&](SlotIn& s) {
        for (const auto& f : s.pending) traceFrame("av.frame_drop.generation_end", s, f);
        s.pending.clear();
        for (auto& identity : s.traceSlots) identity = {};
        if (!s.readySem && s.currentSlot < 0 && s.generation == 0) return;
        vkDeviceWaitIdle(vk.device);
        if(s.consumedSem && s.currentReady>s.lastConsumedSignal) {
            VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            signal.semaphore=s.consumedSem;signal.value=s.currentReady;
            vkSignalSemaphore(vk.device,&signal); // all old GPU reads retired above
        }
        for (uint32_t i = 0; i < FL_MAX_POOL_SIZE; ++i) {
            if (!s.imported[i]) continue;
            const uint32_t key = (s.uid << 4) | i;
            pass.removeSlot(vk, key);
            pool.removeSlot(vk, key);
            s.imported[i] = false;
        }
        if (s.readySem) vkDestroySemaphore(vk.device, s.readySem, nullptr);
        if (s.consumedSem) vkDestroySemaphore(vk.device, s.consumedSem, nullptr);
        s.readySem = s.consumedSem = VK_NULL_HANDLE;
        s.currentSlot = -1;
        s.currentReady = 0;
        s.currentConfirmed = false;
        s.lastConsumedSignal = 0;
        s.pendingConsumed = 0;
    };

    // Import the ring's fence pair as timeline semaphores. Both of them: under
    // FL_GPU_SYNC framelink signals nothing itself, so the consumed fence is
    // ours to advance once our reads have actually completed.
    auto importSync = [&](SlotIn& s) -> bool {
        void* ready = nullptr;
        void* consumed = nullptr;
        if (flSharedReadyFence(s.channel, &ready) != FL_OK ||
            flSharedConsumedFence(s.channel, &consumed) != FL_OK)
            return false;
        return importTimelineSemaphoreWin32(vk, (uint64_t)(uintptr_t)ready, &s.readySem) &&
               importTimelineSemaphoreWin32(vk, (uint64_t)(uintptr_t)consumed, &s.consumedSem);
    };

    for (uint32_t i = 0; i < kInSlots; ++i) {
        SlotIn& s = inSlots[i];
        s.name = options.pipeName + ".in." + std::to_string(i);
        s.uid = nextStreamId++;
        // On OUR adapter, explicitly. framelink would otherwise take the first
        // one DXGI enumerates, which on a laptop with an integrated and a
        // discrete GPU is not the one our Vulkan device is on - and then every
        // import of these buffers fails.
        if (flCreateChannelOnAdapter(s.name.c_str(), kInDefaultW, kInDefaultH,
                                     inputFormat(i,FL_FORMAT_BGRA8), kInPool,
                                     inputFormat(i,FL_FORMAT_BGRA8)==FL_FORMAT_BGRA8?FL_GPU_SYNC:FL_DEFER_RELEASE,
                                     vk.luidValid ? vk.deviceLUID : nullptr,
                                     &s.channel) != FL_OK) {
            VKR_ERR("service: input channel '%s' creation failed", s.name.c_str());
            s.channel = nullptr;
        }
    }
    VKR_LOG("service: %u framelink input slots ready ('%s.in.0' .. '%s.in.%u')", kInSlots,
            options.pipeName.c_str(), options.pipeName.c_str(), kInSlots - 1);

    // M42: the moderation API + the state it drives. Per-slot adoption
    // bookkeeping feeds the roster (fps, last-frame age).
    ControlApi control;
    const bool controlUp = options.controlPort > 0 && control.start(options.controlPort);
    Moderation mod;
    // M43: the moderator's camera gate. Off = the scene stops publishing to
    // the vcam channel; framecam times out and shows its idle card, so the
    // meeting sees "room camera idle", not a frozen frame.
    bool cameraOn = true;
    int64_t slotLastFrameNs[kInSlots] = {};
    uint32_t slotFrameCount[kInSlots] = {};
    float slotFps[kInSlots] = {};
    int64_t fpsWindowStart = nowNs();

    // Kick: transport-level and uniform across every receiver type - close the
    // slot's channel and recreate it. The producer sees FL_DISCONNECTED on its
    // next call; the fresh channel is empty and waiting.
    auto kickSlot = [&](uint32_t i) {
        if (i >= kInSlots || !inSlots[i].channel) return;
        SlotIn& s = inSlots[i];
        VKR_LOG("service: moderator kicked '%s'", s.name.c_str());
        dropRing(s);
        flClose(s.channel);
        s.channel = nullptr;
        s.departing = false;
        s.generation = 0;
        s.currentSlot = -1;
        if (flCreateChannelOnAdapter(s.name.c_str(), kInDefaultW, kInDefaultH, inputFormat(i,FL_FORMAT_BGRA8),
                                     kInPool, inputFormat(i,FL_FORMAT_BGRA8)==FL_FORMAT_BGRA8?FL_GPU_SYNC:FL_DEFER_RELEASE,
                                     vk.luidValid ? vk.deviceLUID : nullptr,
                                     &s.channel) != FL_OK) {
            VKR_ERR("service: could not recreate '%s' after kick", s.name.c_str());
            s.channel = nullptr;
        }
    };

    // M35: attach to a framelink channel that a CONSUMER created. Retried,
    // because the consumer owns the channel and may start after us - the
    // inverse of the old model, where we allocated the ring and the consumer
    // dialled in to collect it.
    auto outputNames=options.sceneOutputs;
    if(outputNames.empty())outputNames.push_back(options.pipeName+".scene");
    std::vector<SceneOut> sceneOuts(outputNames.size());
    for(size_t i=0;i<outputNames.size();i++)sceneOuts[i].name=outputNames[i];

    auto teardownSceneOut = [&](SceneOut& so) {
        if (!so.channel) return;
        vkDeviceWaitIdle(vk.device);
        for (uint32_t i = 0; i < FL_MAX_POOL_SIZE; ++i) {
            so.converters[i].destroy(vk);
            if (so.images[i]) vkDestroyImage(vk.device, so.images[i], nullptr);
            if (so.memories[i]) vkFreeMemory(vk.device, so.memories[i], nullptr);
            so.images[i] = VK_NULL_HANDLE;
            so.memories[i] = VK_NULL_HANDLE;
        }
        if (so.readySem) vkDestroySemaphore(vk.device, so.readySem, nullptr);
        so.readySem = VK_NULL_HANDLE;
        flClose(so.channel);
        so.channel = nullptr;
        so.pendingSlot = -1; so.pendingImage = nullptr;
        VKR_LOG("service: scene channel '%s' released", so.name.c_str());
    };

    auto attachSceneOut = [&](SceneOut& so) {
        if (so.channel || nowNs() < so.nextRetryNs) return;
        so.nextRetryNs = nowNs() + 1000000000ll; // 1 s between attempts
        flChannel* ch = nullptr;
        if (flOpenProducer(so.name.c_str(), &ch) != FL_OK)
            return; // FL_NOT_FOUND until a consumer creates it
        flChannelInfo info{};
        flQuery(ch, &info);
        // We composite with Vulkan, so we must signal the channel's ready fence
        // from our own submit; flSubmit's D3D11 signal would order nothing.
        void* fenceHandle = nullptr;
        if (flSharedReadyFence(ch, &fenceHandle) != FL_OK ||
            !importTimelineSemaphoreWin32(vk, (uint64_t)(uintptr_t)fenceHandle,
                                          &so.readySem)) {
            VKR_ERR("service: scene channel ready-fence import failed");
            flClose(ch);
            return;
        }
        if(info.format!=FL_FORMAT_BGRA8 && info.format!=FL_FORMAT_NV12 && info.format!=FL_FORMAT_RGBA8 && info.format!=FL_FORMAT_RGB10A2){
            vkDestroySemaphore(vk.device,so.readySem,nullptr);so.readySem=VK_NULL_HANDLE;flClose(ch);return;
        }
        so.format=info.format;
        so.channel = ch;
        so.width = info.width;   // the consumer's geometry, not ours
        so.height = info.height;
        so.poolSize = info.poolSize;
        VKR_LOG("service: publishing scene to '%s' (%ux%u, ring of %u)", so.name.c_str(),
                info.width, info.height, info.poolSize);
    };

    // Monitor power-on can take the shared graphics adapter's core resource,
    // blocking both Vulkan and another process's D3D11 Signal. Request power
    // during session setup, before acknowledging onSession/PRIMED/GO; never
    // wait for the first timed adoption to wake the presentation output.
    // A scheduled drop must not release/reacquire the hold and retrigger wake.
    // Legacy non-AV slots still hold power only while actually presenting.
    int powerHeld = 0; // 0 = none, 1 = system, 2 = system+display
    const bool latePowerControl = getenv("VKR_TEST_AV_LATE_POWER_REQUEST") != nullptr;
    auto updatePower = [&](bool timedSession) {
        bool presenting = timedSession && !latePowerControl;
        for (const auto& slot : inSlots)
            presenting = presenting || (slot.currentSlot >= 0 && !slot.departing);
        const bool displaysOut = host.activeDisplayCount() > 0;
        const int powerWant = !presenting ? 0 : (headless && !displaysOut) ? 1 : 2;
        if (powerWant == powerHeld) return;
        const auto previousPower = vkrtrace::call("service.power_request", [&]{
            return SetThreadExecutionState(powerWant == 0 ? ES_CONTINUOUS :
                powerWant == 1 ? (ES_CONTINUOUS | ES_SYSTEM_REQUIRED) :
                (ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED));
        });
        // ES_DISPLAY_REQUIRED requests display-on. Preserve the existing input
        // nudge policy for appliances that also need to dismiss an idle screen;
        // it now happens before timed media, not at first-frame adoption.
        static const bool wakeAllowed = getenv("VKR_NO_DISPLAY_WAKE") == nullptr;
        if (powerWant == 2 && wakeAllowed) {
            INPUT in{}; in.type = INPUT_MOUSE; in.mi.dwFlags = MOUSEEVENTF_MOVE;
            const auto sent = vkrtrace::call("service.display_input", [&]{return SendInput(1, &in, sizeof(in));});
            VKR_LOG("service: display input sent=%u thread=%lu", sent, GetCurrentThreadId());
        }
        powerHeld = powerWant; // one bounded attempt per policy transition
        if (!previousPower) VKR_WARN("service: power request failed");
        VKR_LOG("service: %s %s (presentation %s, timed_session=%d)",
                powerWant == 1 ? "system wake" : "display wake",
                powerWant ? "held" : "released", presenting ? "active" : "idle", timedSession);
    };
    struct ReleasePower {
        ~ReleasePower() { SetThreadExecutionState(ES_CONTINUOUS); }
    } releasePower; // also clear the hold on failure/cancellation/exception

    AvInput avInput(options.avOptions,true);
    // Diagnostic preparation delay is elapsed-time bounded and applied once per
    // session, either before GO or at first use in the explicit legacy control.
    bool preparationDelayDone=false;
    const bool lazyPreparationControl=getenv("VKR_TEST_AV_LAZY_PREPARATION")!=nullptr;
    auto preparationDelay=[&](std::chrono::steady_clock::time_point deadline){
        if(preparationDelayDone)return;preparationDelayDone=true;
        const char* value=getenv("VKR_TEST_AV_PREPARE_DELAY_MS");
        if(!value)return;
        char* tail=nullptr;const auto ms=std::strtoul(value,&tail,10);
        if(!tail || *tail || ms>5000)throw std::runtime_error("invalid native preparation fault delay");
        const auto finish=std::chrono::steady_clock::now()+std::chrono::milliseconds(ms);
        while(std::chrono::steady_clock::now()<finish){
            if(avInput.stop.load())throw std::runtime_error("native preparation cancelled");
            if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("native preparation deadline");
            std::this_thread::sleep_until((std::min)(finish,(std::min)(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(10))));
        }
    };

    bool quit = false;
    HeadlessPacer headlessPacer(std::chrono::steady_clock::now());
    while (!quit) {
        if(options.avExitOnEnd && avInput.done()){exitCode=avInput.succeeded?0:1;break;}
        vkrtrace::Scope loopTrace("service.iteration");
        if (headless) {
            if (finite && videoFramesSeen >= options.headlessFrames) break;
            if (finite && nowNs() > headlessDeadline) {
                VKR_ERR("service headless: no %d frames within 60 s (saw %d)",
                        options.headlessFrames, videoFramesSeen);
                exitCode = 2;
                break;
            }
            // No vsync without a swapchain; pace the whole iteration, not an
            // extra 16ms after conversion/rendering. Never burst to catch up.
            // M43: unless a display output is attached - then its FIFO
            // present paces the loop at the panel's refresh instead.
            if (host.activeDisplayCount() == 0) {
                vkrtrace::Scope pacing("service.headless_pacing");
                std::this_thread::sleep_until(headlessPacer.deadline());
                headlessPacer.advance(std::chrono::steady_clock::now());
            } else headlessPacer.reset(std::chrono::steady_clock::now());
        }

        for(auto&output:sceneOuts)attachSceneOut(output);

        // M38: poll the framelink input slots. Non-blocking (timeout 0): a
        // slot with nothing new must cost the render thread nothing, and the
        // ready fence is waited on by the GPU, not here.
        avInput.service([&](const AvInput::Request& request){
            auto& s=inSlots.front();
            if(request.prepare){
                vkrtrace::Scope preparationTrace("service.native_preparation");
                if(lazyPreparationControl)return; // deterministic old first-use control only
                preparationDelay(request.deadline);
                if(getenv("VKR_TEST_AV_PREPARE_FAIL"))throw std::runtime_error("injected native preparation failure");
                auto checkPreparation=[&]{
                    if(avInput.stop.load())throw std::runtime_error("native preparation cancelled");
                    if(std::chrono::steady_clock::now()>=request.deadline)throw std::runtime_error("native preparation deadline");
                };
                checkPreparation();flChannelInfo info{};
                if(!s.channel || flQuery(s.channel,&info)!=FL_OK)throw std::runtime_error("native preparation channel unavailable");
                if(info.generation!=s.generation){
                    dropRing(s);s.generation=info.generation;s.width=info.width;s.height=info.height;
                    if(!importSync(s))throw std::runtime_error("native preparation fence import failed");
                }
                // These are destination conversion images, never unproduced
                // source pixels. Prepare the existing bounded ring's targets
                // before the final epoch, not during its first timed frames.
                if(info.format!=FL_FORMAT_BGRA8){
                    if(!ensurePool())throw std::runtime_error("native preparation pool failed");
                    for(uint32_t slot=0;slot<info.poolSize;++slot){
                        checkPreparation();const uint32_t key=(s.uid<<4)|slot;
                        if(!pool.addOwnedSurface(vk,key,info.width,info.height))throw std::runtime_error("native preparation surface failed");
                        s.imported[slot]=true;
                        if(passBound && !passNeedsBind && !pass.addSlot(vk,pool,key))throw std::runtime_error("native preparation descriptor failed");
                    }
                    if(!passBound || passNeedsBind){passBound=pass.bindPool(vk,pool);passNeedsBind=false;
                        if(!passBound)throw std::runtime_error("native preparation descriptors failed");}
                }
                checkPreparation();
                std::fprintf(stderr,"AV_NATIVE_PREPARED slots=%u generation=%llu format=%u\n",info.poolSize,(unsigned long long)info.generation,unsigned(info.format));
                return;
            }
            preparationDelayDone=false;
            host.forgetStream(s.uid);dropRing(s);
            if(s.channel)flClose(s.channel);s.channel=nullptr;s.generation=0;
            if(!request.end){s.name=request.name;
                if(flCreateChannelOnAdapter(s.name.c_str(),request.config.video.width,request.config.video.height,
                    (flFormat)request.config.video.format,avInput.ringSlots(),
                    FL_GPU_SYNC,
                    vk.luidValid?vk.deviceLUID:nullptr,&s.channel)!=FL_OK)
                    throw std::runtime_error("A/V video channel creation failed");
                // Two unread frames (AvRingBudget::mailboxSlots): see av_schedule.h.
                if(flSetReceiveQueue(s.channel,AvRingBudget::mailboxSlots)!=FL_OK)
                    throw std::runtime_error("A/V receive queue configuration failed");
            }
            updatePower(!request.end); // completes before onSession is acknowledged
        },!inSlots.front().pending.empty()); // a session end waits for frames still pending
        for (SlotIn& s : inSlots) {
            if (!s.channel) continue;

            flChannelInfo info{};
            flQuery(s.channel, &info);
            if (info.generation != s.generation) {
                // Everything we imported from the old ring is gone - textures
                // and the fence pair both. Re-import lazily as frames arrive.
                dropRing(s);
                s.generation = info.generation;
                s.width = info.width;
                s.height = info.height;
                if (!importSync(s)) {
                    VKR_ERR("service: '%s' fence import failed", s.name.c_str());
                    s.generation = 0; // try again next frame
                    continue;
                }
            }

            flFrame f{};
            const bool scheduled=(&s==&inSlots.front() && avInput.active());
            flResult r=FL_TIMEOUT;
            AvAcquireBudget acquireBudget;
            auto acquirePending=[&]{
                acquireBudget.poll(unsigned(s.pending.size()),AvRingBudget::pendingSlots,[&]{
                    flFrame next{};r=flAcquireFrame(s.channel,&next,0);
                    if(r!=FL_OK)return false;s.pending.push_back(next);avInput.schedule.enqueue(next.sequence,s.pending.size());flRelease(s.channel,&next);return true;
                });
            };
            if(scheduled){
                // Bookkeeping release does NOT recycle deferred/GPU-sync storage.
                // This permits a bounded timestamp queue without blocking acquire.
                acquirePending();
                if(!s.pending.empty()){f=s.pending.front();r=FL_OK;}
            }else r=flAcquireFrame(s.channel,&f,0);
            auto releaseFrame=[&]{if(!scheduled)flRelease(s.channel,&f);};
            if (r == FL_DISCONNECTED) {
                // M31 again: hold the ring so the scene's exit animation has
                // something to sample. The slot itself stays; the next
                // producer bumps the generation and we re-import then.
                if (!s.departing && s.currentSlot >= 0) {
                    s.departing = true;
                    s.departedNs = nowNs();
                    uint64_t ready = 0;
                    if (s.readySem) vkGetSemaphoreCounterValue(vk.device, s.readySem, &ready);
                    VKR_LOG("service: '%s' producer departed; frame %llu %s, ready fence %llu",
                            s.name.c_str(), (unsigned long long)s.currentReady,
                            s.currentConfirmed ? "confirmed" : "not yet confirmed",
                            (unsigned long long)ready);
                }
                continue;
            }
            if (r != FL_OK) continue;

            // A reallocation between the flQuery above and here would leave us
            // holding a frame from a ring we have not imported. Drop it; the
            // next iteration re-imports and the producer resends.
            flChannelInfo now{};
            flQuery(s.channel, &now);
            if (now.generation != s.generation) {
                traceFrame("av.frame_drop.generation_changed", s, f);
                releaseFrame();
                continue;
            }

            if(&s==&inSlots.front() && avInput.active()){
                // Queue metadata without waiting for producer GPU work. CPU
                // mapping still requires completion; observe it without blocking
                // before scheduling/adopting this pending frame.
                if(now.format!=FL_FORMAT_BGRA8) {
                    VkSemaphoreWaitInfo ready{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                    ready.semaphoreCount=1;ready.pSemaphores=&s.readySem;ready.pValues=&f._readyValue;
                    const VkResult readyResult=vkWaitSemaphores(vk.device,&ready,0);
                    if(readyResult==VK_TIMEOUT)continue;
                    if(readyResult!=VK_SUCCESS)throw std::runtime_error("A/V CPU input readiness failed");
                }
                auto decision=avInput.decide(f.ptsNs);
                if(decision==AvSchedule::Decision::Hold){continue;}
                s.pending.pop_front();avInput.schedule.queued=s.pending.size();
                // A full queue skipped the pre-decision acquire. Refill the newly
                // freed slot now, not one render iteration later: otherwise a
                // steady 60 Hz source loses one latest-wins frame every queue cycle.
                // Bookkeeping release retains deferred/GPU-sync ownership; neither
                // capacity nor consumed-fence retirement is changed here.
                acquirePending();
            if(decision!=AvSchedule::Decision::Present){
                    traceFrame(decision==AvSchedule::Decision::Drop ? "av.frame_drop.late" : "av.frame_drop.invalid", s, f);
                    host.forgetStream(s.uid);s.currentSlot=-1;s.pendingConsumed=f._readyValue;
                    releaseFrame();continue;
                }
            }
            traceFrame("av.frame_schedule", s, f);
            auto failedAdoption=[&]{
                traceFrame("av.frame_drop.import_failed", s, f);
                if(scheduled){
                    ++avInput.schedule.importFailures;
                    // Forget retained sampling before releasing through this
                    // frame; existing GPU reads retire through the same fence
                    // path as a deliberately dropped scheduled frame.
                    host.forgetStream(s.uid);s.currentSlot=-1;
                    s.pendingConsumed=f._readyValue;
                }
                releaseFrame();
            };
            // Diagnostic-only failure of 40 consecutive adoption attempts,
            // longer than the eight-slot ring, after initial valid sampling.
            static const bool failAdoption=getenv("VKR_TEST_AV_IMPORT_FAILURES")!=nullptr;
            if(scheduled && failAdoption && avInput.schedule.presented>=20 && avInput.schedule.presented<60){
                failedAdoption();continue;
            }
            if (!ensurePool()) {
                failedAdoption();
                continue;
            }
            const uint32_t key = (s.uid << 4) | f.slot;
            if(now.format!=FL_FORMAT_BGRA8) {
                if(scheduled && lazyPreparationControl)preparationDelay(std::chrono::steady_clock::now()+std::chrono::milliseconds(options.avOptions.timeoutMs));
                if(!uploadFrame(vk,pool,pass,passBound,f.image,key,now)) {failedAdoption();continue;}
                passNeedsBind=false;s.imported[f.slot]=true;
            }
            if (!s.imported[f.slot]) {
                void* h = flImageSharedHandle(f.image);
                if (!pool.addSurfaceWin32(vk, key, (uint64_t)(uintptr_t)h, s.width, s.height)) {
                    VKR_ERR("service: '%s' slot %u import failed", s.name.c_str(), f.slot);
                    failedAdoption();
                    continue;
                }
                if (passNeedsBind) {
                    passBound = pass.bindPool(vk, pool);
                    passNeedsBind = false;
                } else if (!pass.addSlot(vk, pool, key)) {
                    VKR_ERR("service: '%s' slot %u bind failed", s.name.c_str(), f.slot);
                    failedAdoption();
                    continue;
                }
                s.imported[f.slot] = true;
            }

            s.departing = false;
            s.currentSlot = (int64_t)key;
            s.currentReady = f._readyValue;
            s.currentConfirmed = false;
            if (vkrtrace::enabled()) {
                s.traceSlots[f.slot] = {int64_t(key), vkrtrace::id(s.name.c_str()),
                    s.generation, f.sequence, f._readyValue, f.ptsNs};
                traceFrame("av.frame_adopt", s, f);
            }
            slotLastFrameNs[&s - inSlots.data()] = nowNs();
            ++slotFrameCount[&s - inSlots.data()];
            // Release the PREVIOUS frame, not this one: the scene keeps
            // sampling this texture until a newer frame replaces it, so
            // telling the producer it is free would let it be overwritten
            // mid-draw. The client rings do exactly the same.
            if (f._readyValue > 1 && f._readyValue - 1 > s.lastConsumedSignal)
                s.pendingConsumed = f._readyValue - 1;
            ++adoptions;
            ++videoFramesSeen;
            if (f.ptsNs > 0) {
                const int64_t d = nowNs() - f.ptsNs;
                if (d >= 0 && d < 1000000000ll) {
                    const uint64_t us = (uint64_t)(d / 1000);
                    ++hopSamples;
                    hopTotalUs += us;
                    if (us > hopMaxUs) hopMaxUs = us;
                }
            }
            // Bookkeeping only under FL_GPU_SYNC - it signals nothing. The
            // real release is the consumed-fence signal in our submit below.
            releaseFrame();
        }

        // M42: apply the moderator's commands before deciding what is shown.
        std::vector<ControlCommand> commands = control.drainCommands();
        host.takePanelCommands(commands);
        for (const ControlCommand& c : commands) {
            using T = ControlCommand::Type;
            const uint32_t sl = c.slot >= 0 && c.slot < (int)kInSlots ? (uint32_t)c.slot : 0;
            switch (c.type) {
                case T::Layout:
                    if (c.str == "presentation") host.setLayout(SceneLayout::Presentation);
                    else if (c.str == "two-cubes") host.setLayout(SceneLayout::TwoCubes);
                    else if (c.str == "single-cube") host.setLayout(SceneLayout::SingleCube);
                    else if (c.str == "wall") host.setLayout(SceneLayout::Wall);
                    break;
                case T::AudioSelect: avInput.selectSession(c.str);break;
                case T::AudioMute: avInput.muted=c.i!=0;break;
                case T::Pause: avInput.paused=c.i!=0;host.setPaused(c.i != 0); break;
                case T::Config:
                    if (c.i >= 1 && c.i <= (int)kInSlots) mod.maxVisible = (uint32_t)c.i;
                    if (c.d >= 1.0) mod.rotateSeconds = c.d;
                    break;
                case T::Hide: mod.hidden[sl] = true; break;
                case T::Show: mod.hidden[sl] = false; break;
                case T::Kick: kickSlot(sl); break;
                case T::Pin: mod.pinned[sl] = true; mod.toFront(sl); break;
                case T::Unpin: mod.pinned[sl] = false; break;
                case T::Spotlight: mod.spotlight = (int)sl; break;
                case T::Unspotlight: mod.spotlight = -1; break;
                case T::Front: mod.toFront(sl); break;
                case T::Camera:
                    cameraOn = c.i != 0;
                    VKR_LOG("service: camera %s by moderator", cameraOn ? "on" : "off");
                    break;
                case T::Display:
                    // c.slot is the monitor id here. Runs on the render thread
                    // - the one place swapchains may be built and torn down.
                    host.setDisplayActive(vk, c.slot, c.i != 0);
                    break;
            }
        }

        std::vector<SceneHost::StreamRef> streams;
        SceneHost::Extras extras;
        std::vector<VkSemaphore> retireSems;
        std::vector<uint64_t> retireValues;
        std::vector<SlotIn*> retireOwners;
        static const bool traceRetirement = [] {
            const char* p = getenv("VKR_TRACE_RETIRE");
            return p && p[0] == '1';
        }();
        // Diagnostic schema: sequence=current ready value, fence=observed or
        // submitted consumed value, slot=generation, duration_ns=pending depth,
        // pts_ns=current media PTS. These are NOT GPU duration measurements.
        const auto retireTrace = [&](const char* op, const SlotIn& s, uint64_t value, int64_t result) {
            if (!traceRetirement || !vkrtrace::enabled()) return;
            int64_t pts = -1;
            for (const auto& frame : s.traceSlots)
                if (frame.key >= 0 && frame.key == s.currentSlot) {pts=frame.pts;break;}
            vkrtrace::record({op,vkrtrace::clockNs(),uint64_t(s.pending.size()),
                vkrtrace::id(s.name.c_str()),s.currentReady,value,s.generation,pts,result});
        };
        // Reap departures and record liveness. Consumed-fence signals are
        // issued for EVERY live slot - hidden or rotated-out producers must
        // keep flowing, or their rings fill and they stall behind a moderator
        // decision they cannot see.
        bool live[kInSlots] = {};
        // FrameLink 1.0 decision 3. Under FL_GPU_SYNC our submit waits on the
        // ready fence itself, and a producer that dies mid-frame releases that
        // wait (the shared fence reads UINT64_MAX) although its writes may
        // never have run. flFrameConfirmed cannot be used here: it needs the
        // frame still held, and we release for bookkeeping at adoption. So
        // apply its rule ourselves, narrowed: a frame whose fence we saw reach
        // its value while the producer lived is confirmed; one never seen
        // complete whose fence then reads UINT64_MAX is not. The first draw of
        // it cannot be withheld (it is in the submit that presents), but the
        // departure does not keep sampling it for the exit animation.
        static const bool testUnconfirmed = getenv("VKR_TEST_UNCONFIRMED_DEPARTURE") != nullptr;
        for (SlotIn& s : inSlots) {
            if (s.currentSlot < 0 || !s.readySem || s.currentConfirmed) continue;
            uint64_t ready = 0;
            if (vkGetSemaphoreCounterValue(vk.device, s.readySem, &ready) != VK_SUCCESS) continue;
            if (testUnconfirmed && s.departing) ready = UINT64_MAX;
            if (ready != UINT64_MAX) {
                if (ready >= s.currentReady && !testUnconfirmed) s.currentConfirmed = true;
            } else if (s.departing) {
                VKR_LOG("service: '%s' producer died before confirming frame %llu; dropped without the exit animation",
                        s.name.c_str(), (unsigned long long)s.currentReady);
                host.forgetStream(s.uid); // the reap below then drops the ring
            }
        }
        for (SlotIn& s : inSlots) {
            const size_t idx = (size_t)(&s - inSlots.data());
            if (s.departing && s.currentSlot >= 0 &&
                ((nowNs() - s.departedNs) > 3000000000ll || !host.retainsStream((uint64_t)s.uid))) {
                dropRing(s);s.departing=false;s.generation=0;
                continue;
            }
            if (traceRetirement && vkrtrace::enabled() && s.consumedSem) {
                uint64_t completed=0;
                const auto result=vkGetSemaphoreCounterValue(vk.device,s.consumedSem,&completed);
                retireTrace("av.retire_observed",s,completed,result);
            }
            if (s.pendingConsumed && s.consumedSem) {
                retireSems.push_back(s.consumedSem);
                retireValues.push_back(s.pendingConsumed);
                if (traceRetirement && vkrtrace::enabled()) retireOwners.push_back(&s);
                s.lastConsumedSignal = s.pendingConsumed;
                s.pendingConsumed = 0;
            }
            if (s.currentSlot < 0) continue;
            if (s.departing) continue;
            live[idx] = true;
            mod.ensureOrdered((uint32_t)idx);
        }
        // Retired input frames were sampled only by earlier queue submissions.
        // Signal after those reads, BEFORE acquiring the next swapchain image:
        // bundling retirement with the new frame also waits for its vsync and
        // producer-ready semaphore, unnecessarily starving the bounded ring.
        if (!retireSems.empty()) {
            VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            timeline.signalSemaphoreValueCount=uint32_t(retireValues.size());
            timeline.pSignalSemaphoreValues=retireValues.data();
            VkSubmitInfo retire{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            retire.pNext=&timeline;retire.signalSemaphoreCount=uint32_t(retireSems.size());
            retire.pSignalSemaphores=retireSems.data();
            const auto retireResult=vkQueueSubmit(vk.queue,1,&retire,VK_NULL_HANDLE);
            for(size_t i=0;i<retireOwners.size();++i)
                retireTrace("av.retire_submit",*retireOwners[i],retireValues[i],retireResult);
            if(retireResult!=VK_SUCCESS)
                throw std::runtime_error("A/V input retirement submit failed");
        }
        // Selection: spotlight, then pinned, then the carousel over the rest
        // (see Moderation::select). Only the SELECTED streams reach the layout
        // - and only their ready fences are waited on, because only their
        // textures are sampled this frame.
        const std::vector<uint32_t> seated = mod.select(live, nowNs());
        for (uint32_t idx : seated) {
            SlotIn& s = inSlots[idx];
            streams.push_back({(uint64_t)s.uid, s.currentSlot});
            if (s.readySem) {
                extras.waitSems.push_back(s.readySem);
                extras.waitValues.push_back(s.currentReady);
            }
        }
        // M24/M35: publish the scene view for sinks (the camera). Pick a
        // reusable ring slot and record the blit + this frame's ready signal.
        // M25: only while a presentation is ACTIVE. An ATTACHED producer is not
        // enough: receivers (Miracast/AirPlay) take a slot at startup and hold
        // it idle long before anyone casts, so gate on one having actually
        // delivered a frame - otherwise the virtual camera broadcasts an empty
        // scene, which is what the first appliance smoke test showed.
        bool presenting = false;
        for (SlotIn& s : inSlots)
            if (s.currentSlot >= 0 && !s.departing) {
                presenting = true;
                break;
            }

        // Hold across scheduled holds/drops, not just a currently adopted frame.
        updatePower(avInput.active() && !avInput.finished.load());
        const int64_t scenePts=nowNs();
        for (auto& sceneOut : sceneOuts) {
            vkrtrace::Scope outputTrace("service.output_prepare",vkrtrace::id(sceneOut.name.c_str()));
            sceneOut.pendingSlot = -1; sceneOut.pendingImage = nullptr;
            if (sceneOut.channel && presenting && cameraOn) {
                flBuffer buf{};
                // Non-blocking: if the consumer is behind, skip this frame rather
                // than stall the scene. framelink's ring is the back-pressure.
                const flResult acquired = flAcquireBuffer(sceneOut.channel, &buf, 0);
                if (acquired == FL_DISCONNECTED) { teardownSceneOut(sceneOut); continue; }
                if (acquired == FL_OK) {
                    const uint32_t slot = buf.slot;
                    // Import once per slot; flImage is stable for the channel's
                    // lifetime, so the VkImage can be cached against the slot.
                    const bool nv12=sceneOut.format==FL_FORMAT_NV12;
                    if(nv12 && !sceneOut.converters[slot].image){
                        if(!sceneOut.converters[slot].init(vk,flChannelD3D11Device(sceneOut.channel),flImageD3D11(buf.image),sceneOut.width,sceneOut.height)){
                            VKR_ERR("service: NV12 GPU processor initialization failed");teardownSceneOut(sceneOut);continue;
                        }
                    } else if(!nv12 && !sceneOut.images[slot]){
                        if(!importWin32BlitTarget(vk,(uint64_t)(uintptr_t)flImageSharedHandle(buf.image),sceneOut.width,sceneOut.height,&sceneOut.images[slot],&sceneOut.memories[slot],
                            sceneOut.format==FL_FORMAT_RGBA8?VK_FORMAT_R8G8B8A8_UNORM:sceneOut.format==FL_FORMAT_RGB10A2?VK_FORMAT_A2B10G10R10_UNORM_PACK32:VK_FORMAT_B8G8R8A8_UNORM)){
                            VKR_ERR("service: scene blit-target import failed");teardownSceneOut(sceneOut);continue;
                        }
                    }
                    uint64_t value=0;
                    if(nv12 ? (value=++sceneOut.convertValue,true) : flBeginSubmit(sceneOut.channel,&buf,&value)==FL_OK){
                        sceneOut.pendingSlot=(int)slot;sceneOut.pendingImage=buf.image;sceneOut.pendingValue=value;
                        extras.blits.push_back({nv12?sceneOut.converters[slot].image:sceneOut.images[slot],sceneOut.width,sceneOut.height});
                        extras.signalSems.push_back(nv12?sceneOut.converters[slot].inputReady:sceneOut.readySem);
                        extras.signalValues.push_back(value);
                    }
                }
            }
        } // all scene outputs share this render and timestamp

        if (vkrtrace::enabled()) {
            for (const auto& s : inSlots)
                for (const auto& identity : s.traceSlots)
                    if (identity.key >= 0) extras.traceFrames.push_back(identity);
        }
        if(controlUp && control.previewDue())host.requestPreview();
        if (!host.frame(vk, pool, pass, passBound, streams, extras, &quit)) {
            exitCode = 1;
            break;
        }

        // The scene host copies the preview in the frame's own command buffer
        // and hands it over once that frame's fence has completed.
        if (controlUp || host.panelEnabled()) {
            std::vector<uint8_t> bgra;
            uint32_t previewW=0,previewH=0;
            if(host.takePreview(bgra,previewW,previewH))control.publishPreview(bgra.data(),previewW,previewH);
            ControlSnapshot snap;
            snap.presentCalls=host.presentCalls();snap.presentErrors=host.presentErrors();
            snap.presentFirstNs=host.presentFirstNs();snap.presentLastNs=host.presentLastNs();
            switch (host.layout()) {
                case SceneLayout::Presentation: snap.layout = "presentation"; break;
                case SceneLayout::TwoCubes: snap.layout = "two-cubes"; break;
                case SceneLayout::SingleCube: snap.layout = "single-cube"; break;
                case SceneLayout::Wall: snap.layout = "wall"; break;
                default: snap.layout = "?"; break;
            }
            snap.avConfigured=avInput.configured();snap.avActive=avInput.active();snap.avAudioMaster=avInput.audioMaster();snap.avMuted=avInput.muted.load();snap.avPaused=avInput.paused.load();
            snap.avResets=avInput.schedule.resets;snap.avImportFailures=avInput.schedule.importFailures;
            snap.avGeneration=avInput.schedule.generation;
            const auto audioMetrics=avInput.metrics();
            snap.avAudioMetricsValid=audioMetrics.valid;
            const auto& am=audioMetrics.audio;
            snap.avAudioBlocks=am.audioBlocks;snap.avAudioSamples=am.audioSamples;
            snap.avAudioQueueNs=am.queueTimeNs;snap.avAudioPeakQueueNs=am.peakQueueTimeNs;
            snap.avAudioQueueBuffers=am.queueBuffers;snap.avAudioPeakQueueBuffers=am.peakQueueBuffers;
            snap.avAudioQueueEmpty=am.queueEmptyEvents;snap.avAudioQueueFull=am.queueFullEvents;
            snap.avAudioLate=am.lateAudioBlocks;snap.avAudioArrivalDriftNs=am.arrivalDriftNs;
            snap.avPresented=avInput.schedule.presented;snap.avHeld=avInput.schedule.held;
            snap.avSkipped=avInput.schedule.skipped;snap.avQueued=avInput.schedule.queued;snap.avMaxQueued=avInput.schedule.maxQueued;
            snap.avLate=avInput.schedule.late;snap.avInvalid=avInput.schedule.invalid;snap.avErrorNs=avInput.schedule.lastErrorNs;
            snap.paused = host.paused();
            snap.maxVisible = mod.maxVisible;
            snap.rotateSeconds = mod.rotateSeconds;
            snap.spotlightSlot = mod.spotlight;
            snap.cameraOn = cameraOn;
            snap.displaysAvailable = (headless && vk.canDisplay) || host.fullscreen();
            for (const auto& d : host.listDisplays()) {
                ControlDisplayInfo cd;
                cd.id = d.id;
                cd.name = d.name;
                cd.x = d.x;
                cd.y = d.y;
                cd.width = d.width;
                cd.height = d.height;
                cd.primary = d.primary;
                cd.active = d.active;
                cd.u0 = d.u0;
                cd.v0 = d.v0;
                cd.u1 = d.u1;
                cd.v1 = d.v1;
                snap.displays.push_back(std::move(cd));
            }
            for (uint32_t i = 0; i < kInSlots; ++i) {
                SlotIn& sl = inSlots[i];
                if (sl.currentSlot < 0 && !sl.channel) continue;
                ControlStreamInfo st;
                st.slot = i;
                st.width = sl.width;
                st.height = sl.height;
                st.fps = slotFps[i];
                st.ageMs = slotLastFrameNs[i]
                               ? (nowNs() - slotLastFrameNs[i]) / 1000000ll
                               : -1;
                st.connected = sl.currentSlot >= 0 && !sl.departing;
                st.hidden = mod.hidden[i];
                st.pinned = mod.pinned[i];
                st.spotlit = mod.spotlight == (int)i;
                for (uint32_t v : seated)
                    if (v == i) st.visible = true;
                if (st.connected || st.hidden || st.pinned) snap.streams.push_back(st);
                snap.presenting = snap.presenting || st.connected;
            }
            control.publish(snap);
            host.setPanelSnapshot(snap);
        }

        // The submit carrying the blit is queued and will signal the value we
        // reserved, so the frame can be published now.
        for (auto& sceneOut : sceneOuts) {
            vkrtrace::Scope outputTrace("service.output_publish",vkrtrace::id(sceneOut.name.c_str()));
            if (sceneOut.pendingSlot >= 0) {
                flBuffer buf{};
                buf.slot = (uint32_t)sceneOut.pendingSlot;
                // framelink requires the exact acquired buffer, image included;
                // a rebuilt one is refused with FL_INVALID.
                buf.image = sceneOut.pendingImage;
                flResult result=FL_INTERNAL;
                if(sceneOut.format==FL_FORMAT_NV12){
                    // Wait and convert on the GPU, then signal FrameLink from that
                    // same D3D11 context. Never publish NV12 before conversion.
                    if(sceneOut.converters[buf.slot].finish(sceneOut.pendingValue))
                        result=flSubmit(sceneOut.channel,&buf,scenePts);
                }else result=flEndSubmit(sceneOut.channel,&buf,sceneOut.pendingValue,scenePts);
                if(result!=FL_OK)teardownSceneOut(sceneOut);
            }

        }

        if (nowNs() - fpsWindowStart > 2000000000ll) {
            const double secs = (double)(nowNs() - fpsWindowStart) * 1e-9;
            for (uint32_t i = 0; i < kInSlots; ++i) {
                slotFps[i] = (float)((double)slotFrameCount[i] / secs);
                slotFrameCount[i] = 0;
            }
            fpsWindowStart = nowNs();
        }
        if (nowNs() - rateWindowStart > 5000000000ll) {
            size_t liveCount = 0;
            for (SlotIn& s : inSlots)
                if (s.currentSlot >= 0) ++liveCount;
            if (hopSamples) {
                VKR_LOG("service: %llu adoptions in 5s (pool %zu slots, %zu producers) "
                        "hop avg %.2f ms max %.2f ms over %llu",
                        (unsigned long long)adoptions, pool.slots.size(), liveCount,
                        (double)hopTotalUs / (double)hopSamples / 1000.0,
                        (double)hopMaxUs / 1000.0, (unsigned long long)hopSamples);
            } else {
                VKR_LOG("service: %llu adoptions in 5s (pool %zu slots, %zu producers)",
                        (unsigned long long)adoptions, pool.slots.size(), liveCount);
            }
            adoptions = 0;
            hopSamples = hopTotalUs = hopMaxUs = 0;
            rateWindowStart = nowNs();
        }
    }

    vkDeviceWaitIdle(vk.device);
    if (finite && exitCode == 0 && videoFramesSeen >= options.headlessFrames)
        vkrDumpTarget(vk, host.commandPool(), options.dumpPath.c_str());

    if (controlUp) control.stop();
    avInput.shutdown();
    for (SlotIn& s : inSlots) {
        dropRing(s);
        if (s.channel) flClose(s.channel);
        s.channel = nullptr;
    }
    for(auto&output:sceneOuts)teardownSceneOut(output);
    host.destroy(vk);
    pass.destroy(vk);
    pool.destroy(vk);
    vk.destroy();
    return exitCode;
}

} // namespace vkr

#endif // _WIN32

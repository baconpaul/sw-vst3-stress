// a deliberately rude VST3 host for the wrapper's restartComponent paths
#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/common/memorystream.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace Steinberg;
using namespace Steinberg::Vst;

enum class Mode
{
    Juce,
    Wait
};
static Mode gMode = Mode::Juce;
static bool gRude = false;

static thread_local int tInSetActive = 0;
static thread_local int tInRestart = 0;

static std::atomic<uint64_t> gHeartbeat{0};
static std::atomic<const char *> gPhase{"startup"};
static std::atomic<const char *> gAction{"none"};

static std::mutex gStatsLock;
static std::map<std::string, int> gStats;
static std::atomic<int> gWouldDeadlock{0};

static bool onMain() { return pthread_main_np() == 1; }

static std::string flagNames(int32 f)
{
    std::string s;
    auto add = [&](int32 bit, const char *n) {
        if (f & bit)
            s += (s.empty() ? "" : "|") + std::string(n);
    };
    add(kReloadComponent, "Reload");
    add(kIoChanged, "Io");
    add(kParamValuesChanged, "ParamValues");
    add(kLatencyChanged, "Latency");
    add(kParamTitlesChanged, "ParamTitles");
    add(kMidiCCAssignmentChanged, "MidiCC");
    add(kNoteExpressionChanged, "NoteExpr");
    add(kIoTitlesChanged, "IoTitles");
    add(kPrefetchableSupportChanged, "Prefetch");
    add(kRoutingInfoChanged, "Routing");
    add(kKeyswitchChanged, "Keyswitch");
    add(kParamIDMappingChanged, "ParamIDMapping");
    return s.empty() ? "none" : s;
}

static std::string context()
{
    if (!onMain())
        return "off main thread";
    if (tInRestart > 0)
        return "main, nested in host restart handler";
    if (tInSetActive > 0)
        return "main, inside host setActive";
    return "main, run loop (wrapper onIdle)";
}

static void record(const std::string &key)
{
    std::lock_guard<std::mutex> g(gStatsLock);
    gStats[key]++;
}

static std::string utf8(const String128 s)
{
    std::string r;
    for (int i = 0; i < 128 && s[i]; ++i)
        r += s[i] < 128 ? char(s[i]) : '?';
    return r;
}

struct Plug;
static void handleRestartOnMain(Plug &p, int32 flags);

class Handler : public IComponentHandler
{
  public:
    explicit Handler(Plug &p) : plug(p) { FUNKNOWN_CTOR }
    virtual ~Handler() = default;

    tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
    tresult PLUGIN_API performEdit(ParamID, ParamValue) override { return kResultOk; }
    tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
    tresult PLUGIN_API restartComponent(int32 flags) override;

    DECLARE_FUNKNOWN_METHODS

    Plug &plug;
};
IMPLEMENT_FUNKNOWN_METHODS(Handler, IComponentHandler, IComponentHandler::iid)

struct Plug
{
    int index{0};
    IPtr<IComponent> comp;
    FUnknownPtr<IAudioProcessor> proc;
    FUnknownPtr<IEditController> ctrl;
    Handler *handler{nullptr};
    ParamID fftId{0};
    int32 fftSteps{0};
    int32 paramCount{0};

    std::recursive_mutex processLock;
    HostProcessData data;
    ParameterChanges inChanges{64};
    ParameterChanges outChanges{64};
    ParameterChangeTransfer transfer{64};
    EventList events;
    ProcessContext ctx{};

    double sr{48000};
    int32 block{512};
    bool active{false};
    std::atomic<bool> processing{false};
    std::atomic<uint64_t> blocks{0};
    uint32 lastLatency{0};
};

static void activate(Plug &p, double sr, int32 block)
{
    std::lock_guard<std::recursive_mutex> g(p.processLock);
    if (p.active)
        return;
    p.sr = sr;
    p.block = block;

    SpeakerArrangement ins[2] = {SpeakerArr::kStereo, SpeakerArr::kStereo};
    SpeakerArrangement outs[1] = {SpeakerArr::kStereo};
    p.proc->setBusArrangements(ins, 2, outs, 1);

    ProcessSetup setup{kRealtime, kSample32, block, sr};
    p.proc->setupProcessing(setup);
    p.data.unprepare();
    p.data.prepare(*p.comp, block, kSample32);

    ++tInSetActive;
    p.comp->setActive(true);
    --tInSetActive;
    p.active = true;
    p.proc->setProcessing(true);
    p.processing = true;
}

static void deactivate(Plug &p)
{
    std::lock_guard<std::recursive_mutex> g(p.processLock);
    if (!p.active)
        return;
    p.processing = false;
    p.proc->setProcessing(false);
    ++tInSetActive;
    p.comp->setActive(false);
    --tInSetActive;
    p.active = false;
}

// what JUCE's restartComponentOnMessageThread does
static void handleRestartOnMain(Plug &p, int32 flags)
{
    ++tInRestart;
    if (flags & kIoChanged)
    {
        auto sr = p.sr;
        auto block = p.block;
        deactivate(p);
        activate(p, sr, block);
    }
    if (flags & kLatencyChanged)
        p.lastLatency = p.proc->getLatencySamples();
    if (flags & kParamValuesChanged)
        for (int32 i = 0; i < p.paramCount; ++i)
        {
            ParameterInfo info{};
            if (p.ctrl->getParameterInfo(i, info) == kResultOk)
                p.ctrl->getParamNormalized(info.id);
        }
    if (flags & kParamTitlesChanged)
        for (int32 i = 0; i < p.paramCount; ++i)
        {
            ParameterInfo info{};
            p.ctrl->getParameterInfo(i, info);
        }
    --tInRestart;
}

struct Posted
{
    Plug *plug;
    int32 flags;
    dispatch_semaphore_t done;
};

static void runPosted(void *ctx)
{
    auto *ps = static_cast<Posted *>(ctx);
    handleRestartOnMain(*ps->plug, ps->flags);
    if (ps->done)
    {
        dispatch_semaphore_signal(ps->done);
        // the waiter owns it unless it gave up, see restartComponent
    }
    else
    {
        delete ps;
    }
}

tresult PLUGIN_API Handler::restartComponent(int32 flags)
{
    auto ctxName = context();
    record("restart " + flagNames(flags) + " @ " + ctxName);

    if (gMode == Mode::Juce)
    {
        if (onMain())
            handleRestartOnMain(plug, flags);
        else
            dispatch_async_f(dispatch_get_main_queue(), new Posted{&plug, flags, nullptr}, runPosted);
        return kResultTrue;
    }

    // the #697 model: a re-entrant restart is posted to the message thread and waited for
    const bool reentrant = onMain() && (tInSetActive > 0 || tInRestart > 0);
    if (onMain() && !reentrant)
    {
        handleRestartOnMain(plug, flags);
        return kResultTrue;
    }

    auto sem = dispatch_semaphore_create(0);
    auto *ps = new Posted{&plug, flags, sem};
    dispatch_async_f(dispatch_get_main_queue(), ps, runPosted);
    auto rc = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    if (rc != 0)
    {
        ++gWouldDeadlock;
        record("WOULD DEADLOCK " + flagNames(flags) + " @ " + ctxName);
        fprintf(stderr, "  [wait host] restartComponent(%s) gave up after 2s @ %s (phase %s)\n",
                flagNames(flags).c_str(), ctxName.c_str(), gPhase.load());
        // leaked on purpose: the posted block still runs later and signals
    }
    else
    {
        delete ps;
    }
    return kResultTrue;
}

static void spin(double secs)
{
    auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(secs);
    while (std::chrono::steady_clock::now() < end)
    {
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
        ++gHeartbeat;
    }
}

static void audioLoop(std::vector<std::unique_ptr<Plug>> *plugs, std::atomic<bool> *running)
{
    while (*running)
    {
        bool any = false;
        for (auto &pp : *plugs)
        {
            auto &p = *pp;
            std::unique_lock<std::recursive_mutex> l(p.processLock, std::try_to_lock);
            if (!l.owns_lock() || !p.processing)
                continue;
            any = true;
            p.inChanges.clearQueue();
            p.outChanges.clearQueue();
            p.transfer.transferChangesTo(p.inChanges);
            p.events.clear();
            p.ctx.sampleRate = p.sr;
            p.ctx.tempo = 120;
            p.ctx.timeSigNumerator = 4;
            p.ctx.timeSigDenominator = 4;
            p.ctx.state = ProcessContext::kPlaying | ProcessContext::kTempoValid |
                          ProcessContext::kTimeSigValid;
            p.data.numSamples = p.block;
            p.data.processMode = kRealtime;
            p.data.symbolicSampleSize = kSample32;
            p.data.inputParameterChanges = &p.inChanges;
            p.data.outputParameterChanges = &p.outChanges;
            p.data.inputEvents = &p.events;
            p.data.processContext = &p.ctx;
            p.proc->process(p.data);
            p.ctx.projectTimeSamples += p.block;
            ++p.blocks;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(any ? 1000 : 200));
    }
}

static void rudeLoop(std::vector<std::unique_ptr<Plug>> *plugs, std::atomic<bool> *running)
{
    std::mt19937 rng(7);
    while (*running)
    {
        for (auto &pp : *plugs)
        {
            auto &p = *pp;
            p.proc->getLatencySamples();
            p.ctrl->getParamNormalized(p.fftId);
            if (rng() % 8 == 0)
            {
                MemoryStream s;
                p.comp->getState(&s);
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
}

static void watchdog(std::atomic<bool> *running)
{
    uint64_t last = gHeartbeat;
    int still = 0;
    while (*running)
    {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        auto now = gHeartbeat.load();
        if (now == last)
        {
            if (++still >= 8)
            {
                fprintf(stderr, "\n*** HANG: main thread stuck for 8s in phase '%s', action '%s'\n",
                        gPhase.load(), gAction.load());
                fflush(stderr);
                _exit(3);
            }
        }
        else
        {
            still = 0;
            last = now;
        }
    }
}

static void setFft(Plug &p, int32 step)
{
    ParamValue v = p.fftSteps > 0 ? double(step) / double(p.fftSteps) : 0.0;
    p.transfer.addChange(p.fftId, v, 0);
    p.ctrl->setParamNormalized(p.fftId, v);
}

int main(int argc, char **argv)
{
    std::string path;
    double stressSecs = 20;
    int instances = 2;
    for (int i = 1; i < argc; ++i)
    {
        std::string a = argv[i];
        if (a == "--mode" && i + 1 < argc)
            gMode = std::string(argv[++i]) == "wait" ? Mode::Wait : Mode::Juce;
        else if (a == "--seconds" && i + 1 < argc)
            stressSecs = atof(argv[++i]);
        else if (a == "--instances" && i + 1 < argc)
            instances = atoi(argv[++i]);
        else if (a == "--rude")
            gRude = true;
        else
            path = a;
    }
    if (path.empty())
    {
        fprintf(stderr,
                "usage: swstress [--mode juce|wait] [--seconds N] [--instances N] [--rude] plugin.vst3\n");
        return 2;
    }
    printf("mode=%s rude=%d instances=%d stress=%.0fs\n", gMode == Mode::Juce ? "juce" : "wait",
           gRude, instances, stressSecs);

    std::atomic<bool> dogRunning{true};
    std::thread dog(watchdog, &dogRunning);

    std::string err;
    auto module = VST3::Hosting::Module::create(path, err);
    if (!module)
    {
        fprintf(stderr, "load failed: %s\n", err.c_str());
        return 2;
    }
    VST3::Hosting::ClassInfo effectInfo;
    bool found = false;
    for (auto &ci : module->getFactory().classInfos())
        if (ci.category() == kVstAudioEffectClass)
        {
            effectInfo = ci;
            found = true;
            break;
        }
    if (!found)
    {
        fprintf(stderr, "no audio effect class\n");
        return 2;
    }

    auto hostApp = owned(new HostApplication());
    std::vector<std::unique_ptr<Plug>> plugs;

    gPhase = "cold activation";
    for (int i = 0; i < instances; ++i)
    {
        auto p = std::make_unique<Plug>();
        p->index = i;
        p->comp = module->getFactory().createInstance<IComponent>(effectInfo.ID());
        if (!p->comp || p->comp->initialize(hostApp) != kResultOk)
        {
            fprintf(stderr, "instance %d failed\n", i);
            return 2;
        }
        p->proc = FUnknownPtr<IAudioProcessor>(p->comp);
        p->ctrl = FUnknownPtr<IEditController>(p->comp);
        if (!p->proc || !p->ctrl)
        {
            fprintf(stderr, "not a single-component effect\n");
            return 2;
        }
        p->handler = new Handler(*p);
        p->ctrl->setComponentHandler(p->handler);

        p->paramCount = p->ctrl->getParameterCount();
        for (int32 k = 0; k < p->paramCount; ++k)
        {
            ParameterInfo info{};
            if (p->ctrl->getParameterInfo(k, info) == kResultOk && utf8(info.title) == "FFT Size")
            {
                p->fftId = info.id;
                p->fftSteps = info.stepCount;
            }
        }
        for (int32 d : {kInput, kOutput})
            for (int32 b = 0; b < p->comp->getBusCount(kAudio, d); ++b)
                p->comp->activateBus(kAudio, d, b, true);
        for (int32 b = 0; b < p->comp->getBusCount(kEvent, kInput); ++b)
            p->comp->activateBus(kEvent, kInput, b, true);

        gAction = "getLatencySamples while inactive";
        auto inactiveLatency = p->proc->getLatencySamples();
        gAction = "first setActive(true)";
        activate(*p, 48000, 512);
        gAction = "getLatencySamples after activate";
        p->lastLatency = p->proc->getLatencySamples();
        printf("instance %d: fft param id=%u steps=%d, latency inactive=%u active=%u\n", i, p->fftId,
               p->fftSteps, inactiveLatency, p->lastLatency);
        plugs.push_back(std::move(p));
    }
    gAction = "spin";
    spin(0.3);

    std::atomic<bool> audioRunning{true};
    std::thread audio(audioLoop, &plugs, &audioRunning);
    std::atomic<bool> rudeRunning{true};
    std::thread rude;
    if (gRude)
        rude = std::thread(rudeLoop, &plugs, &rudeRunning);

    gPhase = "fft size sweep";
    for (auto &pp : plugs)
        for (int32 s = 0; s <= pp->fftSteps; ++s)
        {
            gAction = "fft change";
            setFft(*pp, s);
            gAction = "spin";
            spin(0.15);
            printf("instance %d fft step %d -> latency %u\n", pp->index, s, pp->proc->getLatencySamples());
        }

    gPhase = "stress";
    std::mt19937 rng(1234);
    const double srs[] = {44100, 48000, 96000};
    const int32 blocks[] = {64, 128, 512, 1024};
    auto stressEnd = std::chrono::steady_clock::now() + std::chrono::duration<double>(stressSecs);
    int actions = 0;
    while (std::chrono::steady_clock::now() < stressEnd)
    {
        auto &p = *plugs[rng() % plugs.size()];
        switch (rng() % 6)
        {
        case 0:
        case 1:
            gAction = "fft change";
            setFft(p, int32(rng() % (p.fftSteps + 1)));
            break;
        case 2:
            gAction = "reactivate with new setup";
            deactivate(p);
            activate(p, srs[rng() % 3], blocks[rng() % 4]);
            break;
        case 3:
        {
            gAction = "state round trip";
            MemoryStream s;
            p.comp->getState(&s);
            int64 pos;
            s.seek(0, IBStream::kIBSeekSet, &pos);
            p.comp->setState(&s);
            break;
        }
        case 4:
            gAction = "latency query while inactive, then activate";
            deactivate(p);
            p.proc->getLatencySamples();
            activate(p, p.sr, p.block);
            break;
        case 5:
            gAction = "controller-side fft change";
            p.ctrl->setParamNormalized(p.fftId, double(rng() % (p.fftSteps + 1)) / std::max(1, p.fftSteps));
            break;
        }
        ++actions;
        gAction = "spin";
        spin(0.01 + (rng() % 20) * 0.001);
    }

    gPhase = "shutdown";
    gAction = "stop threads";
    rudeRunning = false;
    if (rude.joinable())
        rude.join();
    audioRunning = false;
    audio.join();
    spin(0.3);
    uint64_t totalBlocks = 0;
    for (auto &pp : plugs)
    {
        totalBlocks += pp->blocks;
        gAction = "deactivate";
        deactivate(*pp);
        pp->ctrl->setComponentHandler(nullptr);
        gAction = "terminate";
        pp->comp->terminate();
    }
    spin(0.1);
    dogRunning = false;
    dog.join();

    printf("\n%d stress actions, %llu blocks processed\n", actions, (unsigned long long)totalBlocks);
    printf("restartComponent calls by flags and the context they arrived in:\n");
    for (auto &[k, v] : gStats)
        printf("  %5d  %s\n", v, k.c_str());
    if (gMode == Mode::Wait)
        printf("wait host: %d restarts would have deadlocked\n", gWouldDeadlock.load());
    printf("completed without hanging\n");
    for (auto &pp : plugs)
        pp->comp = nullptr;
    plugs.clear();
    return 0;
}

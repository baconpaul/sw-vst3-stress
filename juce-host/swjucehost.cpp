// hosts a VST3 through JUCE's own VST3 hosting and pokes it until something gives
#include <juce_audio_processors/juce_audio_processors.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>

using namespace juce;

static std::atomic<uint64_t> gBeat{0};
static std::atomic<const char *> gAction{"startup"};

struct Instance : AudioProcessorListener
{
    std::unique_ptr<AudioPluginInstance> plugin;

    // host side: no processBlock while the host itself re-prepares
    std::mutex hostLock;
    std::atomic<bool> prepared{false};
    std::atomic<int> block{512};
    double sr{48000};

    AudioProcessorParameter *fft{}, *overlap{}, *window{};
    std::vector<AudioProcessorParameter *> fxSelect;

    int prepareDepth{0};
    std::atomic<int> latencyChanges{0}, paramInfoChanges{0}, programChanges{0}, stateChanges{0};
    std::atomic<int> changedOffMessageThread{0};
    std::atomic<int> restarts{0}, restartsInsideHostPrepare{0}, latencyOnlyInsideHostPrepare{0};
    std::atomic<uint64_t> blocks{0};

    void audioProcessorParameterChanged(AudioProcessor *, int, float) override {}

    void audioProcessorChanged(AudioProcessor *, const ChangeDetails &d) override
    {
        // a handled restartComponent always ends in updateHostDisplay with both of these set
        auto isRestart = d.programChanged && d.parameterInfoChanged;
        if (isRestart)
            ++restarts;
        if (!MessageManager::getInstance()->isThisTheMessageThread())
            ++changedOffMessageThread;
        else if (prepareDepth > 0)
        {
            if (isRestart)
                ++restartsInsideHostPrepare;
            else if (d.latencyChanged)
                ++latencyOnlyInsideHostPrepare;
        }
        if (d.latencyChanged)
            ++latencyChanges;
        if (d.parameterInfoChanged)
            ++paramInfoChanges;
        if (d.programChanged)
            ++programChanges;
        if (d.nonParameterStateChanged)
            ++stateChanges;
    }

    void prepare(double newSr, int newBlock)
    {
        std::lock_guard<std::mutex> g(hostLock);
        prepared = false;
        ++prepareDepth;
        plugin->releaseResources();
        sr = newSr;
        block = newBlock;
        plugin->setRateAndBufferSizeDetails(newSr, newBlock);
        plugin->prepareToPlay(newSr, newBlock);
        --prepareDepth;
        prepared = true;
    }

    void release()
    {
        std::lock_guard<std::mutex> g(hostLock);
        prepared = false;
        plugin->releaseResources();
    }
};

static void setSteps(AudioProcessorParameter *p, int step, bool gesture)
{
    if (!p)
        return;
    auto n = std::max(2, p->getNumSteps());
    auto v = float(step % n) / float(n - 1);
    if (gesture)
    {
        p->beginChangeGesture();
        p->setValueNotifyingHost(v);
        p->endChangeGesture();
    }
    else
    {
        p->setValue(v);
    }
}

class HostApp : public JUCEApplication, private Timer
{
  public:
    const String getApplicationName() override { return "swjucehost"; }
    const String getApplicationVersion() override { return "0.1"; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const String &commandLine) override
    {
        auto args = StringArray::fromTokens(commandLine, true);
        String path;
        for (int i = 0; i < args.size(); ++i)
        {
            auto a = args[i].unquoted();
            if (a == "--seconds")
                seconds = args[++i].getDoubleValue();
            else if (a == "--instances")
                numInstances = args[++i].getIntValue();
            else if (a == "--automation-thread")
                automationThread = true;
            else
                path = a;
        }
        if (path.isEmpty())
        {
            fprintf(stderr, "usage: swjucehost [--seconds N] [--instances N] [--automation-thread] plugin.vst3\n");
            setApplicationReturnValue(2);
            quit();
            return;
        }
        printf("swjucehost: JUCE %s, %d instance(s), %.0fs, automation thread %s\n",
               SystemStats::getJUCEVersion().toRawUTF8(), numInstances, seconds,
               automationThread ? "on" : "off");

        watchdog = std::thread([this] { watch(); });

        formats.addFormat(std::make_unique<VST3PluginFormat>());
        VST3PluginFormat fmt;
        OwnedArray<PluginDescription> types;
        gAction = "scan";
        fmt.findAllTypesForFile(types, path);
        if (types.isEmpty())
        {
            fprintf(stderr, "no VST3 types in %s\n", path.toRawUTF8());
            setApplicationReturnValue(2);
            quit();
            return;
        }

        for (int i = 0; i < numInstances; ++i)
        {
            auto inst = std::make_unique<Instance>();
            String err;
            gAction = "createPluginInstance";
            inst->plugin = formats.createPluginInstance(*types[0], 48000, 512, err);
            if (!inst->plugin)
            {
                fprintf(stderr, "create failed: %s\n", err.toRawUTF8());
                setApplicationReturnValue(2);
                quit();
                return;
            }
            inst->plugin->addListener(inst.get());
            for (auto *p : inst->plugin->getParameters())
            {
                auto n = p->getName(64);
                if (n == "FFT Size")
                    inst->fft = p;
                else if (n == "Overlap Factor")
                    inst->overlap = p;
                else if (n == "Window Type")
                    inst->window = p;
                else if (n.endsWith("FX Select"))
                    inst->fxSelect.push_back(p);
            }
            gAction = "first prepareToPlay";
            inst->prepare(48000, 512);
            printf("instance %d: %s, %d params, %d programs, latency %d, fft %s, %d fx selects\n", i,
                   inst->plugin->getName().toRawUTF8(), inst->plugin->getParameters().size(),
                   inst->plugin->getNumPrograms(), inst->plugin->getLatencySamples(),
                   inst->fft ? "found" : "MISSING", (int)inst->fxSelect.size());
            instances.push_back(std::move(inst));
        }

        audio = std::thread([this] { audioLoop(); });
        if (automationThread)
            automation = std::thread([this] { automationLoop(); });

        start = Time::getMillisecondCounterHiRes();
        startTimer(5);
    }

    void shutdown() override
    {
        stopTimer();
        running = false;
        if (automation.joinable())
            automation.join();
        if (audio.joinable())
            audio.join();
        for (auto &inst : instances)
        {
            gAction = "release";
            inst->release();
            inst->plugin->removeListener(inst.get());
            gAction = "delete plugin";
            inst->plugin.reset();
        }
        watchdogRunning = false;
        if (watchdog.joinable())
            watchdog.join();
    }

    void systemRequestedQuit() override { quit(); }
    void anotherInstanceStarted(const String &) override {}

  private:
    void timerCallback() override
    {
        ++gBeat;
        if (Time::getMillisecondCounterHiRes() - start > seconds * 1000.0)
        {
            stopTimer();
            report();
            quit();
            return;
        }

        auto &inst = *instances[rng() % instances.size()];
        ++actions;
        switch (rng() % 12)
        {
        case 0:
        case 1:
        case 2:
            gAction = "FFT Size (gesture, message thread)";
            setSteps(inst.fft, int(rng()), true);
            break;
        case 3:
            gAction = "Overlap Factor";
            setSteps(inst.overlap, int(rng()), true);
            break;
        case 4:
            gAction = "Window Type";
            setSteps(inst.window, int(rng()), true);
            break;
        case 5:
        case 6:
            if (!inst.fxSelect.empty())
            {
                gAction = "FX Select";
                setSteps(inst.fxSelect[rng() % inst.fxSelect.size()], int(rng()), true);
            }
            break;
        case 7:
            if (inst.plugin->getNumPrograms() > 0)
            {
                gAction = "setCurrentProgram";
                inst.plugin->setCurrentProgram(int(rng() % inst.plugin->getNumPrograms()));
            }
            break;
        case 8:
        {
            gAction = "state round trip";
            MemoryBlock mb;
            inst.plugin->getStateInformation(mb);
            inst.plugin->setStateInformation(mb.getData(), int(mb.getSize()));
            break;
        }
        case 9:
        {
            gAction = "re-prepare with new rate and block";
            static const double srs[] = {44100, 48000, 96000};
            static const int blocks[] = {64, 128, 256, 512, 1024};
            inst.prepare(srs[rng() % 3], blocks[rng() % 5]);
            break;
        }
        case 10:
        {
            gAction = "random parameter";
            auto &ps = inst.plugin->getParameters();
            if (!ps.isEmpty())
            {
                auto *p = ps[int(rng() % ps.size())];
                p->beginChangeGesture();
                p->setValueNotifyingHost(float(rng() % 1000) / 999.0f);
                p->endChangeGesture();
            }
            break;
        }
        case 11:
            gAction = "latency read";
            inst.plugin->getLatencySamples();
            break;
        }
        gAction = "message loop";
    }

    void audioLoop()
    {
        AudioBuffer<float> storage(16, 4096);
        MidiBuffer midi;
        Random noise;
        while (running)
        {
            for (auto &ip : instances)
            {
                auto &inst = *ip;
                std::unique_lock<std::mutex> l(inst.hostLock, std::try_to_lock);
                if (!l.owns_lock() || !inst.prepared)
                    continue;
                auto ch = std::min(16, std::max(inst.plugin->getTotalNumInputChannels(),
                                                inst.plugin->getTotalNumOutputChannels()));
                auto n = inst.block.load();
                AudioBuffer<float> view(storage.getArrayOfWritePointers(), ch, n);
                for (int c = 0; c < ch; ++c)
                    for (int s = 0; s < n; ++s)
                        view.setSample(c, s, noise.nextFloat() * 0.1f - 0.05f);
                midi.clear();
                inst.plugin->processBlock(view, midi);
                ++inst.blocks;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // a host's automation lane, writing from its own thread
    void automationLoop()
    {
        std::mt19937 r(99);
        while (running)
        {
            for (auto &ip : instances)
            {
                auto &inst = *ip;
                switch (r() % 4)
                {
                case 0:
                    setSteps(inst.fft, int(r()), false);
                    break;
                case 1:
                    if (!inst.fxSelect.empty())
                        setSteps(inst.fxSelect[r() % inst.fxSelect.size()], int(r()), false);
                    break;
                default:
                {
                    auto &ps = inst.plugin->getParameters();
                    ps[int(r() % ps.size())]->setValue(float(r() % 1000) / 999.0f);
                    break;
                }
                }
                ++automationWrites;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }

    void watch()
    {
        auto last = gBeat.load();
        int still = 0;
        while (watchdogRunning)
        {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            auto now = gBeat.load();
            if (now == last && isTimerRunning())
            {
                if (++still >= 10)
                {
                    fprintf(stderr, "\n*** HANG: message thread stuck 10s, last action '%s'\n", gAction.load());
                    fflush(stderr);
                    std::abort();
                }
            }
            else
            {
                still = 0;
                last = now;
            }
        }
    }

    void report()
    {
        printf("\n%d message-thread actions, %llu automation writes\n", actions,
               (unsigned long long)automationWrites.load());
        for (size_t i = 0; i < instances.size(); ++i)
        {
            auto &inst = *instances[i];
            printf("instance %zu: %llu blocks, latency now %d\n", i, (unsigned long long)inst.blocks.load(),
                   inst.plugin->getLatencySamples());
            printf("  audioProcessorChanged: latency %d, param info %d, program %d, state %d\n",
                   inst.latencyChanges.load(), inst.paramInfoChanges.load(), inst.programChanges.load(),
                   inst.stateChanges.load());
            printf("  restarts handled: %d, of which %d inside the host's own prepareToPlay (sent from setActive)\n",
                   inst.restarts.load(), inst.restartsInsideHostPrepare.load());
            printf("  JUCE's own pre-activation latency update inside prepareToPlay: %d; callbacks off the message "
                   "thread: %d\n",
                   inst.latencyOnlyInsideHostPrepare.load(), inst.changedOffMessageThread.load());
        }
        printf("completed without hanging\n");
    }

    AudioPluginFormatManager formats;
    std::vector<std::unique_ptr<Instance>> instances;
    std::thread audio, automation, watchdog;
    std::atomic<bool> running{true}, watchdogRunning{true};
    std::atomic<uint64_t> automationWrites{0};
    std::mt19937 rng{4321};
    double seconds{30};
    int numInstances{2};
    bool automationThread{false};
    double start{0};
    int actions{0};
};

START_JUCE_APPLICATION(HostApp)

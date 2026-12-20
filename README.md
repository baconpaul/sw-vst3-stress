# sw-vst3-stress

Two small VST3 hosts for stressing a [clap-wrapper](https://github.com/free-audio/clap-wrapper) VST3: where it calls `IComponentHandler::restartComponent`, and whether any host deadlocks on it. They were written against [SpectrumWorx](https://github.com/surge-synthesizer/SpectrumWorx), whose latency is its FFT size and which asks for a restart when that changes. Both are macOS-only as written.

## juce-host: JUCE's own VST3 hosting

`juce-host/swjucehost.cpp` is a JUCE console app that loads the plugin through JUCE's `VST3PluginFormat` and stresses it:

- an audio thread calling `processBlock`;
- every 5ms the message thread does one random thing: change FFT Size, Overlap Factor, Window Type or a module's FX Select, `setCurrentProgram`, a state round trip, re-prepare with a new sample rate and block size, set a random parameter, or read the latency;
- `--automation-thread` adds a thread calling `setValue` on random parameters every 0.5ms;
- a watchdog aborts if the message thread stalls for 10s.

It counts restarts JUCE handled, and how many arrived inside the host's own `prepareToPlay`, which means they were sent from inside `setActive`. A handled restart always ends in `updateHostDisplay` with both programChanged and parameterInfoChanged set; that is how it is told apart from the latency update JUCE does itself before activating.

The parameter names are SpectrumWorx's. With another plugin only the random-parameter, program, state and re-prepare actions do anything.

```
cmake -S juce-host -B juce-host/build -GNinja -DCMAKE_BUILD_TYPE=Release -DJUCE_DIR=/path/to/JUCE
cmake --build juce-host/build
juce-host/build/swjucehost_artefacts/Release/swjucehost --seconds 90 --instances 4 --automation-thread Plugin.vst3
```

## sdk-host: where each restart arrives

`sdk-host/swstress.cpp` is a host built directly on the VST3 SDK's hosting classes. It records each `restartComponent` by where it arrived from: inside the host's `setActive`, nested in the host's own restart handler, the run loop (the wrapper's idle), or off the main thread.

- `--mode juce` answers a restart the way JUCE 8 does: on the message thread it handles it there and then, with `kIoChanged` meaning deactivate and reactivate; from any other thread it posts it to the message thread.
- `--mode wait` follows the model in clap-wrapper #697. A restart that arrives on the main thread while the host is inside its own `setActive` or restart handler is posted to the main thread and waited for, which can never complete. A 2s timeout means that would-be deadlock is counted instead of hanging. A restart from the main thread's run loop is handled where it arrives, as in juce mode. One from another thread is posted and waited for, which completes.
- `--rude` adds a thread calling `getLatencySamples`, `getParamNormalized` and `getState` off the main thread.

It links the static libraries the wrapper's `vst3_validator` target builds, so build that first in the plugin's build directory:

```
cmake --build <plugin build> --target vst3_validator
SDK=<plugin build>/src/clap-first/cpm/vst3sdk     # wherever the wrapper fetched the VST3 SDK
LIBS=<plugin build>/validator-build/lib/Debug
clang++ -std=gnu++17 -O1 -DDEVELOPMENT=1 -DSMTG_RENAME_ASSERT=1 -fobjc-arc -I$SDK \
  sdk-host/swstress.cpp $SDK/public.sdk/source/vst/hosting/module_mac.mm \
  $SDK/public.sdk/source/common/memorystream.cpp \
  $LIBS/libsdk_hosting.a $LIBS/libsdk_common.a $LIBS/libbase.a $LIBS/libpluginterfaces.a \
  -framework Cocoa -o sdk-host/swstress
sdk-host/swstress --mode juce --rude --seconds 20 Plugin.vst3
sdk-host/swstress --mode wait --seconds 3 --instances 1 Plugin.vst3
```

The FFT Size lookup is SpectrumWorx-specific; without it the FFT phases do nothing.

## License

MIT. See `LICENSE`.

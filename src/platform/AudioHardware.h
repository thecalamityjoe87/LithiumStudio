#pragma once

#include <juce_audio_devices/juce_audio_devices.h>
#include <optional>

namespace lithium::platform
{

/*  Makes the device manager's lists notice sound cards that were plugged in
    or removed. Call it every second or so; true means the lists changed.

    macOS and Windows tell JUCE about changes themselves, so there this does
    nothing. On Linux, JUCE lists the ALSA devices once and never again, so
    this watches /proc/asound/cards and has the list scanned afresh when it
    changes, and again for a few calls after, as a new card isn't always
    usable right away. `watch` is the caller's memory between calls.
*/
struct HardwareWatch
{
    juce::String cards;
    int scansLeft = 0;
};

bool refreshAudioDeviceLists (juce::AudioDeviceManager&, HardwareWatch& watch);

/*  JUCE lists JACK's devices (the other programs connected to JACK, and the
    sound card as "system") once, as the app starts. If JACK wasn't running
    then, the list is empty for good: this looks again, so a JACK server
    started since can be chosen. Only an empty list is looked at again, so
    nothing in use is ever replaced. Call it before showing the device
    picker; it does nothing where JACK isn't offered.
*/
void rescanJackIfEmpty (juce::AudioDeviceManager&);

/*  The OS's ID for the calling thread (Linux's gettid, Windows'
    GetCurrentThreadId; 0 on macOS). It's a system call, so the audio thread
    should ask once, not every block.
*/
std::int64_t currentThreadId();

/*  Gives a thread real-time priority, so the rest of the desktop can't keep
    it waiting: an audio thread that's late by a millisecond is a click.

    macOS already runs audio threads that way, so there this does nothing;
    on Windows a thread asks for itself (see scheduleAsProAudio). On Linux, JUCE's ALSA thread runs at ordinary priority, and most
    users aren't allowed to raise it themselves. This tries directly first,
    then asks RealtimeKit (the service PipeWire uses for the same thing), or,
    in a Flatpak, the Realtime portal. If the thread ever hogs the CPU for a
    long stretch it's put back to ordinary priority, so an overloaded session
    can't freeze the desktop. A thread that's real-time already (JACK's,
    whose server chose its priority) keeps that priority, but it's still
    put back if it hogs the CPU.

    It waits on D-Bus: call it from the message thread, never the audio
    thread. True if the thread is now real-time.
*/
bool makeThreadRealtime (std::int64_t threadId);

/*  Windows: asks the multimedia scheduler (MMCSS) to run the calling thread
    as a "Pro Audio" task, or (false) to stop. Windows' own way of giving a
    thread real-time priority, and it only works on the thread itself, so
    the audio thread and each render worker call it as they start.

    JUCE asks for it on its WASAPI thread, but not with ASIO, where the
    driver's thread has whatever priority the driver gave it, and Tracktion's
    render workers only get the highest ordinary priority. An ordinary thread
    can be kept waiting, or moved to a slow core, while the audio thread waits
    for it at the end of each block.

    Once per thread: asking again is cheap and changes nothing. The first ask
    waits on a system service, so not inside a block that matters (the first
    block after a device starts is fine). True if the thread is a Pro Audio
    task now. Does nothing (false) elsewhere.
*/
bool scheduleAsProAudio (bool shouldJoin);

/*  Tells the CPU-limit handler that a thread made real-time is gone (or
    about to go), so it never touches the thread that gets its ID next.
    Safe on any thread.
*/
void forgetRealtimeThread (std::int64_t threadId);

/*  Whether a thread runs at real-time priority right now (it may have been
    put back since makeThreadRealtime, or never got it). Empty on macOS and
    Windows, where the OS looks after audio threads itself.
*/
std::optional<bool> isThreadRealtime (std::int64_t threadId);

/*  Keeps a thread on the CPU's fastest cores. Many CPUs mix fast
    "performance" cores with slower "efficiency" ones (Intel's since the 12th
    generation, desktop ones included), and Linux puts a real-time thread on
    whichever core is free, without regard to its speed:
    on the development laptop the same session cost the audio thread 30% of
    its time on a performance core, 50% on an efficiency core and 93% on a
    low-power one (docs/perf-report.md, section 3.2).

    "Fastest" = within 10% of the fastest core, by amd-pstate's own ranking
    of the cores where it has one (AMD's mixed CPUs give every core the same
    top speed), otherwise by top speed.

    On Windows, the cores of the highest "efficiency class" Windows reports
    (the performance cores), given to the thread as its CPU sets: a strong
    preference rather than a hard limit, so the user's own affinity setting
    (Task Manager's "Set affinity") still wins.

    On a CPU whose cores are all alike this changes nothing (and returns
    false). False on macOS, where the audio workgroup does this job. Call it
    from the message thread, like makeThreadRealtime.
*/
bool keepOnFastestCores (std::int64_t threadId);

/*  Asks the desktop's power profile service (power-profiles-daemon) to run
    in performance mode until this is called with false, or the app quits.

    On battery the usual "balanced" profile tells the CPU to save power
    (amd-pstate and intel_pstate's balance_power), so it runs slowly and
    speeds up late. An audio thread wakes up every few milliseconds with a
    short burst of work, which is just what that setting is slowest at: the
    same session that plays cleanly on mains power drops out on battery.
    Nothing the app may change itself (CPU settings, /dev/cpu_dma_latency)
    is open to an ordinary user; asking for a profile hold is, and it's what
    GameMode does for games. The desktop shows who holds it (GNOME's power
    menu: "performance mode ... by Lithium Studio").

    On Windows it turns off power throttling ("EcoQoS") for the app instead.
    Windows 11 runs a process it thinks is in the background (its window
    isn't in front, say, or is minimized) slowly and on the efficiency cores,
    and ignores its timer requests; that's no good while it's playing or
    recording. The power plan itself is the user's choice and stays as it is.

    Only changes anything when the wanted state changes, so it's cheap to
    call often. Waits on D-Bus on Linux: message thread only. True if held
    now. False on macOS.
*/
bool holdPerformanceProfile (bool shouldHold);

} // namespace lithium::platform

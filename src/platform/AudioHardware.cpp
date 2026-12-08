#include "platform/AudioHardware.h"

#if JUCE_LINUX
 #include <alsa/asoundlib.h>
 #include <array>
 #include <sched.h>
 #include <signal.h>
 #include <sys/resource.h>
 #include <sys/syscall.h>
 #include <systemd/sd-bus.h>
 #include <unistd.h>
#elif JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
 #include <avrt.h>   // MMCSS (avrt.lib, see CMakeLists.txt)
#endif

namespace lithium::platform
{

bool refreshAudioDeviceLists (juce::AudioDeviceManager& manager, HardwareWatch& watch)
{
   #if JUCE_LINUX
    const auto cards = juce::File ("/proc/asound/cards").loadFileAsString();

    // The first call only notes what's there.
    if (watch.cards.isEmpty())
    {
        watch.cards = cards;
        return false;
    }

    // A card is listed in /proc before its device files are usable, so one scan can miss it: scan again for a while.
    if (cards != watch.cards)
    {
        watch.cards = cards;
        watch.scansLeft = 6;
    }

    if (watch.scansLeft == 0)
        return false;

    --watch.scansLeft;

    juce::AudioIODeviceType* stale = nullptr;

    for (auto* type : manager.getAvailableDeviceTypes())
        if (type->getTypeName() == "ALSA")
            stale = type;

    if (stale == nullptr)
        return false;

    // JUCE's ALSA list never scans twice, so a new one stands in for the old.
    std::unique_ptr<juce::AudioIODeviceType> fresh (juce::AudioIODeviceType::createAudioIODeviceType_ALSA());

    if (fresh == nullptr)
        return false;

    // ALSA caches its configuration, so a card plugged in since wouldn't be listed.
    snd_config_update_free_global();
    fresh->scanForDevices();

    if (fresh->getDeviceNames (true) == stale->getDeviceNames (true)
         && fresh->getDeviceNames (false) == stale->getDeviceNames (false))
        return false;

    manager.removeAudioDeviceType (stale);
    manager.addAudioDeviceType (std::move (fresh));
    manager.sendChangeMessage();   // so an open device picker updates too
    return true;
   #else
    juce::ignoreUnused (manager, watch);
    return false;
   #endif
}

void rescanJackIfEmpty (juce::AudioDeviceManager& manager)
{
    for (auto* type : manager.getAvailableDeviceTypes())
    {
        if (type->getTypeName() == "JACK" && type->getDeviceNames (true).isEmpty()
             && type->getDeviceNames (false).isEmpty())
            type->scanForDevices();
    }
}

//==============================================================================
#if JUCE_LINUX
namespace
{
    // Below PipeWire's own threads (88) when we have the right to choose;
    // RealtimeKit caps it lower anyway (20 by default).
    constexpr int preferredPriority = 70;

    // The threads made real-time (the audio thread and Tracktion's render
    // workers), for the signal handler below; 0 = a free slot. Plain atomics
    // in a fixed array, as the handler can't take locks or allocate.
    std::array<std::atomic<pid_t>, 16> realtimeThreads {};

    void rememberRealtimeThread (pid_t tid)
    {
        for (auto& slot : realtimeThreads)
            if (slot.load() == tid)
                return;

        for (auto& slot : realtimeThreads)
            if (pid_t empty = 0; slot.compare_exchange_strong (empty, tid))
                return;
    }

    // The kernel sends SIGXCPU when a real-time thread has run for too long
    // without a break (the RLIMIT_RTTIME soft limit), and kills the app at
    // the hard limit. Putting the thread back to ordinary priority stops the
    // count. (Only system calls are safe in a signal handler; this is one.)
    //
    // All of them go back, not just the one that ran too long: the session is
    // too heavy, and a real-time audio thread waiting on an ordinary worker
    // would only spin. RealtimeAudioThread asks again once the load is light.
    //
    // SCHED_RESET_ON_FORK must stay set: RealtimeKit (and makeThreadRealtime
    // below) set it, and only a privileged process may clear it. Asking for
    // plain SCHED_OTHER fails with EPERM, the thread stays real-time, and the
    // kernel kills the app 100 ms later at the hard limit. That was the crash
    // when the CPU meter got near 90-100%.
    void onCpuLimit (int)
    {
        for (auto& slot : realtimeThreads)
        {
            if (const auto tid = slot.load())
            {
                sched_param ordinary {};
                sched_setscheduler (tid, SCHED_OTHER | SCHED_RESET_ON_FORK, &ordinary);
            }
        }
    }

    // RealtimeKit only helps a process that limits how long its real-time
    // threads may run without a break, and the limit is a good idea anyway.
    void limitRealtimeRuns (rlim_t maxMicroseconds)
    {
        rlimit limit {};
        getrlimit (RLIMIT_RTTIME, &limit);

        // The hard limit can only come down.
        const auto hard = juce::jmin (limit.rlim_max, maxMicroseconds);
        limit = { hard / 2, hard };
        setrlimit (RLIMIT_RTTIME, &limit);

        struct sigaction action {};
        action.sa_handler = onCpuLimit;
        sigemptyset (&action.sa_mask);
        action.sa_flags = SA_RESTART;
        sigaction (SIGXCPU, &action, nullptr);
    }

    // RealtimeKit and the Realtime portal have the same methods and
    // properties; they live on different buses under different names.
    struct RealtimeService
    {
        bool sessionBus;
        const char* name;
        const char* path;
        const char* interface;
    };

    bool askService (const RealtimeService& service, pid_t tid)
    {
        sd_bus* bus = nullptr;

        if ((service.sessionBus ? sd_bus_open_user (&bus) : sd_bus_open_system (&bus)) < 0)
            return false;

        // A unique_ptr with a custom deleter closes the connection however
        // this function returns.
        std::unique_ptr<sd_bus, decltype (&sd_bus_flush_close_unref)> closer (bus, &sd_bus_flush_close_unref);

        sd_bus_error error = SD_BUS_ERROR_NULL;
        std::int32_t maxPriority = 0;
        std::int64_t maxRunMicroseconds = 0;

        sd_bus_get_property_trivial (bus, service.name, service.path, service.interface,
                                     "MaxRealtimePriority", &error, 'i', &maxPriority);
        sd_bus_error_free (&error);

        sd_bus_get_property_trivial (bus, service.name, service.path, service.interface,
                                     "RTTimeUSecMax", &error, 'x', &maxRunMicroseconds);
        sd_bus_error_free (&error);

        if (maxPriority <= 0)
            return false;

        if (maxRunMicroseconds > 0)
            limitRealtimeRuns ((rlim_t) maxRunMicroseconds);

        const int result = sd_bus_call_method (bus, service.name, service.path, service.interface,
                                               "MakeThreadRealtimeWithPID", &error, nullptr, "ttu",
                                               (std::uint64_t) getpid(), (std::uint64_t) tid,
                                               (std::uint32_t) juce::jmin ((int) maxPriority, preferredPriority));
        if (result < 0)
            DBG ("Real-time audio thread refused by " << service.name << ": " << error.message);

        sd_bus_error_free (&error);
        return result >= 0;
    }
}
#endif

std::int64_t currentThreadId()
{
   #if JUCE_LINUX
    return (std::int64_t) syscall (SYS_gettid);
   #elif JUCE_WINDOWS
    return (std::int64_t) GetCurrentThreadId();
   #else
    return 0;
   #endif
}

#if JUCE_WINDOWS
namespace
{
    // The calling thread's MMCSS registration, if it asked for one.
    thread_local HANDLE proAudioTask = nullptr;
}
#endif

bool scheduleAsProAudio (bool shouldJoin)
{
   #if JUCE_WINDOWS
    if (! shouldJoin)
    {
        if (proAudioTask != nullptr)
            AvRevertMmThreadCharacteristics (proAudioTask);

        proAudioTask = nullptr;
        return false;
    }

    if (proAudioTask == nullptr)
    {
        DWORD taskIndex = 0;   // 0 = a new task

        // HIGH: a step above JUCE's WASAPI thread (NORMAL), as these are the
        // threads a block waits on. MMCSS still leaves a share of every core
        // to ordinary threads (its "system responsiveness"), so a session
        // that's too heavy slows the desktop but can't freeze it.
        if ((proAudioTask = AvSetMmThreadCharacteristicsW (L"Pro Audio", &taskIndex)) != nullptr)
            AvSetMmThreadPriority (proAudioTask, AVRT_PRIORITY_HIGH);
        else
            DBG ("Pro Audio scheduling refused: error " << (int) GetLastError());
    }

    return proAudioTask != nullptr;
   #else
    juce::ignoreUnused (shouldJoin);
    return false;
   #endif
}

bool makeThreadRealtime (std::int64_t threadId)
{
   #if JUCE_LINUX
    const auto tid = (pid_t) threadId;

    if (tid <= 0)
        return false;

    rememberRealtimeThread (tid);
    limitRealtimeRuns (200000);   // 200 ms, RealtimeKit's usual limit

    // JACK's audio thread comes real-time already, at the priority its server
    // chose to fit with the rest of the graph: that stays. (It's remembered
    // above all the same, so a run that's too long puts it back to ordinary
    // priority instead of the kernel killing the app.)
    if (const int policy = sched_getscheduler (tid) & ~SCHED_RESET_ON_FORK;
        policy == SCHED_FIFO || policy == SCHED_RR)
        return true;

    // Allowed for users with a real-time limit (e.g. in the "audio" group).
    // SCHED_RESET_ON_FORK: anything the thread starts is ordinary again.
    sched_param param {};
    param.sched_priority = preferredPriority;

    if (sched_setscheduler (tid, SCHED_RR | SCHED_RESET_ON_FORK, &param) == 0)
        return true;

    // Everyone else asks a service that's allowed to. Inside a Flatpak only
    // the portal can be reached.
    if (juce::File ("/.flatpak-info").exists())
        return askService ({ true, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                             "org.freedesktop.portal.Realtime" }, tid);

    return askService ({ false, "org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1",
                         "org.freedesktop.RealtimeKit1" }, tid);
   #else
    juce::ignoreUnused (threadId);
    return false;
   #endif
}

void forgetRealtimeThread (std::int64_t threadId)
{
   #if JUCE_LINUX
    // Thread IDs are reused (by any process), so a gone thread's mustn't stay
    // where the signal handler would demote whatever thread gets it next.
    for (auto& slot : realtimeThreads)
        if (pid_t tid = (pid_t) threadId; tid > 0)
            slot.compare_exchange_strong (tid, 0);
   #else
    juce::ignoreUnused (threadId);
   #endif
}

std::optional<bool> isThreadRealtime (std::int64_t threadId)
{
   #if JUCE_LINUX
    if (threadId <= 0)
        return false;

    // -1 if the thread is gone. The reset-on-fork flag comes back with the policy.
    const int policy = sched_getscheduler ((pid_t) threadId);
    return policy >= 0 && ((policy & ~SCHED_RESET_ON_FORK) == SCHED_FIFO || (policy & ~SCHED_RESET_ON_FORK) == SCHED_RR);
   #else
    juce::ignoreUnused (threadId);
    return std::nullopt;
   #endif
}

bool keepOnFastestCores (std::int64_t threadId)
{
   #if JUCE_LINUX
    const auto tid = (pid_t) threadId;

    if (tid <= 0)
        return false;

    // The cores this process may use (a cpu_set_t is a bit per core).
    cpu_set_t allowed;
    CPU_ZERO (&allowed);

    if (sched_getaffinity (0, sizeof (allowed), &allowed) != 0)
        return false;

    // Each allowed core's speed, from one of the kernel's cpufreq files, the
    // same file for every core (0 if a core doesn't have it).
    const auto readSpeeds = [&allowed] (const char* file)
    {
        std::vector<std::pair<int, int>> speeds;   // core, speed

        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        {
            if (! CPU_ISSET (cpu, &allowed))
                continue;

            const juce::File f ("/sys/devices/system/cpu/cpu" + juce::String (cpu) + "/cpufreq/" + file);
            const int speed = f.existsAsFile() ? f.loadFileAsString().trim().getIntValue() : 0;

            if (speed <= 0)
                return std::vector<std::pair<int, int>>();

            speeds.push_back ({ cpu, speed });
        }

        return speeds;
    };

    // AMD's mixed CPUs (Zen 4 with Zen 4c, say) give every core the same top
    // speed in cpuinfo_max_freq, but amd-pstate ranks them: on the Ryzen 5
    // PRO 8540U, 196 for the two Zen 4 cores, 141 for the four Zen 4c ones.
    // Elsewhere (Intel's mixed CPUs, say) the top speeds differ.
    auto speeds = readSpeeds ("amd_pstate_prefcore_ranking");

    if (speeds.empty())
        speeds = readSpeeds ("cpuinfo_max_freq");

    if (speeds.empty())
        return false;   // speeds unknown (a VM, say): leave the scheduler to it

    int fastest = 0;

    for (auto [cpu, speed] : speeds)
        fastest = juce::jmax (fastest, speed);

    cpu_set_t fast;
    CPU_ZERO (&fast);

    for (auto [cpu, speed] : speeds)
        if (speed >= fastest * 9 / 10)
            CPU_SET (cpu, &fast);

    // All cores alike: nothing to choose.
    if (CPU_COUNT (&fast) == (int) speeds.size())
        return false;

    return sched_setaffinity (tid, sizeof (fast), &fast) == 0;
   #elif JUCE_WINDOWS
    if (threadId <= 0)
        return false;

    // Every logical core, as a list of variable-length entries (the first
    // call asks for the size).
    const auto process = GetCurrentProcess();
    ULONG size = 0;
    GetSystemCpuSetInformation (nullptr, 0, &size, process, 0);

    if (size == 0)
        return false;

    juce::HeapBlock<char> info (size);

    if (! GetSystemCpuSetInformation (reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION> (info.get()), size, &size, process, 0))
        return false;

    // Each core's ID and efficiency class (higher = faster; on a 12th
    // generation Intel, 1 for the performance cores, 0 for the efficiency
    // ones). Cores Windows has set aside for another process are left out.
    std::vector<std::pair<ULONG, BYTE>> cores;

    for (ULONG offset = 0; offset < size;)
    {
        const auto& entry = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*> (info.get() + offset);

        if (entry.Size == 0)
            break;

        if (entry.Type == CpuSetInformation
             && ! (entry.CpuSet.Allocated && ! entry.CpuSet.AllocatedToTargetProcess))
            cores.push_back ({ entry.CpuSet.Id, entry.CpuSet.EfficiencyClass });

        offset += entry.Size;
    }

    BYTE fastest = 0;

    for (auto [id, efficiencyClass] : cores)
        fastest = juce::jmax (fastest, efficiencyClass);

    std::vector<ULONG> fast;

    for (auto [id, efficiencyClass] : cores)
        if (efficiencyClass == fastest)
            fast.push_back (id);

    // All cores alike (or none listed): nothing to choose.
    if (fast.empty() || fast.size() == cores.size())
        return false;

    const auto thread = OpenThread (THREAD_SET_LIMITED_INFORMATION, FALSE, (DWORD) threadId);

    if (thread == nullptr)
        return false;

    const bool done = SetThreadSelectedCpuSets (thread, fast.data(), (ULONG) fast.size()) != FALSE;
    CloseHandle (thread);
    return done;
   #else
    juce::ignoreUnused (threadId);
    return false;
   #endif
}

#if JUCE_LINUX
namespace
{
    // The hold lasts while the connection that asked for it stays open:
    // power-profiles-daemon drops a hold when its owner leaves the bus, so
    // a crash can't leave the laptop in performance mode. Message thread only.
    struct ProfileHold
    {
        sd_bus* bus = nullptr;
        const char* service = nullptr;   // which of the daemon's two names answered
        std::uint32_t cookie = 0;
        bool held = false;

        ~ProfileHold()   { if (bus != nullptr) sd_bus_flush_close_unref (bus); }
    };

    ProfileHold& profileHold()
    {
        static ProfileHold hold;
        return hold;
    }
}
#endif

bool holdPerformanceProfile (bool shouldHold)
{
   #if JUCE_LINUX
    auto& h = profileHold();

    if (shouldHold == h.held)
        return h.held;

    if (! shouldHold)
    {
        sd_bus_call_method (h.bus, h.service, "/org/freedesktop/UPower/PowerProfiles",
                            "org.freedesktop.UPower.PowerProfiles", "ReleaseProfile",
                            nullptr, nullptr, "u", h.cookie);
        h.held = false;
        return false;
    }

    if (h.bus == nullptr && sd_bus_open_system (&h.bus) < 0)
    {
        h.bus = nullptr;
        return false;
    }

    // The daemon's current name first, then the one it had before 0.20 (and
    // still answers to), on the same path and interface.
    for (auto* service : { "org.freedesktop.UPower.PowerProfiles", "net.hadess.PowerProfiles" })
    {
        sd_bus_error error = SD_BUS_ERROR_NULL;
        sd_bus_message* reply = nullptr;

        const int result = sd_bus_call_method (h.bus, service, "/org/freedesktop/UPower/PowerProfiles",
                                               "org.freedesktop.UPower.PowerProfiles", "HoldProfile",
                                               &error, &reply, "sss", "performance",
                                               "Playing audio without dropouts",
                                               "io.github.thecalamityjoe87.LithiumStudio");
        if (result >= 0 && sd_bus_message_read (reply, "u", &h.cookie) >= 0)
        {
            h.service = service;
            h.held = true;
        }
        else
        {
            DBG ("Performance power profile not held (" << service << "): "
                   << (error.message != nullptr ? error.message : "no reply"));
        }

        sd_bus_message_unref (reply);
        sd_bus_error_free (&error);

        if (h.held)
            break;
    }

    return h.held;
   #elif JUCE_WINDOWS
    static bool held = false;

    if (shouldHold == held)
        return held;

    // A bit in ControlMask with the same bit clear in StateMask turns that
    // kind of throttling off; ControlMask 0 hands the choice back to Windows.
    PROCESS_POWER_THROTTLING_STATE state {};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;

    if (shouldHold)
    {
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
       #ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION   // Windows 11 SDK
        state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
       #endif
    }

    const auto apply = [&state]
    {
        return SetProcessInformation (GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof (state)) != FALSE;
    };

    bool done = apply();

    // Windows 10 doesn't know the timer bit and refuses the lot: the speed alone.
    if (! done && shouldHold && state.ControlMask != PROCESS_POWER_THROTTLING_EXECUTION_SPEED)
    {
        state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        done = apply();
    }

    if (done)
        held = shouldHold;
    else
        DBG ("Power throttling setting refused: error " << (int) GetLastError());

    return held;
   #else
    juce::ignoreUnused (shouldHold);
    return false;
   #endif
}

} // namespace lithium::platform

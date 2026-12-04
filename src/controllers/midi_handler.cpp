#include "controllers/midi_handler.hpp"
#include "controllers/midi_dispatcher.hpp"
#include "controllers/kaoss_fx_manager.hpp"
#include "gui/settings_dialog.hpp"
#include "engine/deck_engine.hpp"
#include "audio/wasapi_output.hpp"

#include <obs-module.h>

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <thread>
#include <chrono>

#pragma comment(lib, "winmm.lib")

namespace {

HMIDIIN g_midi_in = nullptr;
HMIDIIN g_clock_in = nullptr;
std::mutex g_midi_in_mutex;
char g_device_name[MAXPNAMELEN] = {};
std::string g_desired_clock_in_name;
char g_clock_in_name[MAXPNAMELEN] = {};

HMIDIOUT g_midi_out = nullptr;
HMIDIOUT g_clock_out = nullptr;
std::mutex g_midi_out_mutex;
int g_current_out_device_id = -1;
char g_out_device_name[MAXPNAMELEN] = {};
std::string g_desired_clock_out_name;
char g_clock_out_name[MAXPNAMELEN] = {};

std::atomic<bool> g_connected{false};
std::atomic<bool> g_main_in_handles_clock{true};
std::atomic<bool> g_clock_send_enabled{false};
std::atomic<bool> g_clock_thread_running{false};
std::thread g_clock_thread;
std::atomic<bool> g_feedback_thread_running{false};
std::thread g_feedback_thread;
WasapiOutput g_controller_audio_keepalive;
std::atomic<bool> g_is_kaoss_hardware{false};

std::mutex g_clock_rx_mutex;
std::chrono::steady_clock::time_point g_last_tick_tp{};
std::vector<int64_t> g_tick_intervals_us;
double g_smoothed_ext_bpm = 0.0;
double g_last_published_ext_bpm = 0.0;
std::atomic<double> g_ext_clock_bpm{128.0};
std::atomic<int64_t> g_last_ext_clock_ms{0};

std::string lowercase(std::string value)
{
    for (char &character : value) {
        character = static_cast<char>(
            std::tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

bool is_target_device(const char *device_name)
{
    if (!device_name)
        return false;

    const std::string name = lowercase(device_name);
    if (name.find("network") != std::string::npos || name.find("rtpmidi") != std::string::npos)
        return false;

    return name.find("kaoss") != std::string::npos ||
           name.find("traktor") != std::string::npos ||
           name.find("korg") != std::string::npos ||
           name.find("pioneer") != std::string::npos ||
           name.find("numark") != std::string::npos ||
           name.find("hercules") != std::string::npos ||
           name.find("reloop") != std::string::npos ||
           name.find("denon") != std::string::npos ||
           name.find("dj") != std::string::npos;
}

void CALLBACK clock_in_proc(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

void close_clock_in_locked()
{
    if (g_clock_in) {
        midiInStop(g_clock_in);
        midiInReset(g_clock_in);
        midiInClose(g_clock_in);
        g_clock_in = nullptr;
    }
    g_clock_in_name[0] = '\0';
}

void reconcile_clock_input_locked()
{
    const bool share_with_main = g_desired_clock_in_name.empty() ||
                                 (g_midi_in && g_device_name[0] != '\0' &&
                                  g_desired_clock_in_name == g_device_name);

    if (share_with_main) {
        close_clock_in_locked();
        g_main_in_handles_clock.store(true, std::memory_order_relaxed);
        return;
    }

    g_main_in_handles_clock.store(false, std::memory_order_relaxed);

    if (g_clock_in && g_desired_clock_in_name == g_clock_in_name) {
        return; // Already open on desired dedicated Clock IN device
    }

    close_clock_in_locked();

    const UINT count = midiInGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIINCAPSA caps = {};
        if (midiInGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            if (g_desired_clock_in_name == caps.szPname) {
                MMRESULT res = midiInOpen(
                    &g_clock_in,
                    i,
                    reinterpret_cast<DWORD_PTR>(clock_in_proc),
                    0,
                    CALLBACK_FUNCTION);
                if (res == MMSYSERR_NOERROR) {
                    if (midiInStart(g_clock_in) == MMSYSERR_NOERROR) {
                        std::strncpy(g_clock_in_name, caps.szPname, sizeof(g_clock_in_name) - 1);
                        g_clock_in_name[sizeof(g_clock_in_name) - 1] = '\0';
                        blog(LOG_INFO, "[obs-vj-deck] Dedicated MIDI Clock IN connected: %s (id: %u)", g_clock_in_name, i);
                    } else {
                        midiInClose(g_clock_in);
                        g_clock_in = nullptr;
                    }
                } else {
                    blog(LOG_WARNING, "[obs-vj-deck] Failed to open dedicated MIDI Clock IN '%s' (err=%u)", caps.szPname, res);
                }
                break;
            }
        }
    }
}

void close_clock_out_locked()
{
    if (g_clock_out) {
        midiOutReset(g_clock_out);
        midiOutClose(g_clock_out);
        g_clock_out = nullptr;
    }
    g_clock_out_name[0] = '\0';
}

void reconcile_clock_output_locked()
{
    const bool share_with_main = g_desired_clock_out_name.empty() ||
                                 (g_midi_out && g_out_device_name[0] != '\0' &&
                                  g_desired_clock_out_name == g_out_device_name);

    if (share_with_main) {
        close_clock_out_locked();
        return;
    }

    if (g_clock_out && g_desired_clock_out_name == g_clock_out_name) {
        return; // Already open on desired dedicated Clock OUT device
    }

    close_clock_out_locked();

    const UINT count = midiOutGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIOUTCAPSA caps = {};
        if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            if (g_desired_clock_out_name == caps.szPname) {
                MMRESULT res = midiOutOpen(&g_clock_out, i, 0, 0, CALLBACK_NULL);
                if (res == MMSYSERR_NOERROR) {
                    std::strncpy(g_clock_out_name, caps.szPname, sizeof(g_clock_out_name) - 1);
                    g_clock_out_name[sizeof(g_clock_out_name) - 1] = '\0';
                    blog(LOG_INFO, "[obs-vj-deck] Dedicated MIDI Clock OUT connected: %s (id: %u)", g_clock_out_name, i);
                } else {
                    blog(LOG_WARNING, "[obs-vj-deck] Failed to open dedicated MIDI Clock OUT '%s' (err=%u)", caps.szPname, res);
                }
                break;
            }
        }
    }
}

void reset_clock_rx_state()
{
    std::lock_guard<std::mutex> lock(g_clock_rx_mutex);
    g_last_tick_tp = std::chrono::steady_clock::time_point{};
    g_tick_intervals_us.clear();
    g_smoothed_ext_bpm = 0.0;
    g_last_published_ext_bpm = 0.0;
    g_last_ext_clock_ms.store(0, std::memory_order_relaxed);
}

void send_clock_byte(uint8_t status_byte)
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);
    HMIDIOUT target = g_clock_out ? g_clock_out : g_midi_out;
    if (target) {
        midiOutShortMsg(target, static_cast<DWORD>(status_byte));
    }
}

bool handle_incoming_clock_byte(uint8_t status)
{
    if (status == 0xF8U) { // MIDI Timing Clock (24 PPQN)
        const auto now_tp = std::chrono::steady_clock::now();
        const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now_tp.time_since_epoch()).count();
        g_last_ext_clock_ms.store(now_ms, std::memory_order_relaxed);

        double published_bpm = 0.0;
        bool should_publish = false;

        {
            std::lock_guard<std::mutex> lock(g_clock_rx_mutex);
            if (g_last_tick_tp.time_since_epoch().count() != 0) {
                const auto delta_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    now_tp - g_last_tick_tp).count();

                if (delta_us > 150000) {
                    // Clock paused/restarted: discard stale intervals
                    g_tick_intervals_us.clear();
                    g_smoothed_ext_bpm = 0.0;
                } else if (delta_us >= 4000 && delta_us <= 120000) {
                    g_tick_intervals_us.push_back(delta_us);
                    if (g_tick_intervals_us.size() > 24) {
                        g_tick_intervals_us.erase(g_tick_intervals_us.begin());
                    }

                    if (g_tick_intervals_us.size() >= 12) {
                        int64_t sum_us = 0;
                        for (int64_t interval : g_tick_intervals_us) {
                            sum_us += interval;
                        }
                        const double avg_tick_us = static_cast<double>(sum_us) /
                                                   static_cast<double>(g_tick_intervals_us.size());
                        if (avg_tick_us > 100.0) {
                            const double raw_bpm = 60000000.0 / (avg_tick_us * 24.0);
                            if (raw_bpm >= 40.0 && raw_bpm <= 300.0) {
                                if (g_smoothed_ext_bpm <= 0.0 || std::abs(raw_bpm - g_smoothed_ext_bpm) > 2.0) {
                                    g_smoothed_ext_bpm = raw_bpm;
                                } else {
                                    g_smoothed_ext_bpm = g_smoothed_ext_bpm * 0.75 + raw_bpm * 0.25;
                                }

                                if (g_last_published_ext_bpm <= 0.0 ||
                                    std::abs(g_smoothed_ext_bpm - g_last_published_ext_bpm) >= 0.05) {
                                    g_last_published_ext_bpm = std::round(g_smoothed_ext_bpm * 100.0) / 100.0;
                                }
                                published_bpm = g_last_published_ext_bpm;
                                should_publish = true;
                            }
                        }
                    }
                }
            }
            g_last_tick_tp = now_tp;
        }

        if (should_publish && published_bpm >= 40.0 && published_bpm <= 300.0) {
            g_ext_clock_bpm.store(published_bpm, std::memory_order_relaxed);
            if (DeckPair *decks = vdj_decks()) {
                decks->setExternalMidiBpm(published_bpm);
            }
        }
        return true;
    }

    if (status == 0xFAU || status == 0xFBU) { // MIDI Start / Continue
        if (status == 0xFAU) {
            std::lock_guard<std::mutex> lock(g_clock_rx_mutex);
            g_tick_intervals_us.clear();
            g_last_tick_tp = std::chrono::steady_clock::time_point{};
        }
        DeckPair *decks = vdj_decks();
        if (decks && decks->masterMode() == DeckPair::MASTER_EXT_MIDI) {
            if (DeckPlayer *da = vj_deck_a(); da && da->isSync()) da->setPlaying(true);
            if (DeckPlayer *db = vj_deck_b(); db && db->isSync()) db->setPlaying(true);
        }
        return true;
    }

    if (status == 0xFCU) { // MIDI Stop
        DeckPair *decks = vdj_decks();
        if (decks && decks->masterMode() == DeckPair::MASTER_EXT_MIDI) {
            if (DeckPlayer *da = vj_deck_a(); da && da->isSync()) da->setPlaying(false);
            if (DeckPlayer *db = vj_deck_b(); db && db->isSync()) db->setPlaying(false);
        }
        return true;
    }

    return false;
}

void CALLBACK clock_in_proc(HMIDIIN,
                            UINT message,
                            DWORD_PTR,
                            DWORD_PTR parameter,
                            DWORD_PTR)
{
    if (message != MIM_DATA)
        return;

    const DWORD packed_message = static_cast<DWORD>(parameter);
    const auto status = static_cast<unsigned char>(packed_message & 0xFFU);
    handle_incoming_clock_byte(status);
}

void CALLBACK midi_in_proc(HMIDIIN,
                           UINT message,
                           DWORD_PTR,
                           DWORD_PTR parameter,
                           DWORD_PTR)
{
    if (message != MIM_DATA)
        return;

    const DWORD packed_message = static_cast<DWORD>(parameter);
    const auto status = static_cast<unsigned char>(packed_message & 0xFFU);
    const auto data1 = static_cast<unsigned char>((packed_message >> 8U) & 0xFFU);
    const auto data2 = static_cast<unsigned char>((packed_message >> 16U) & 0xFFU);

    // Handle MIDI System Real-Time Clock/Transport (if Clock IN shares the main MIDI IN port)
    if (status >= 0xF8U) {
        if (g_main_in_handles_clock.load(std::memory_order_relaxed)) {
            if (handle_incoming_clock_byte(status)) {
                return;
            }
        } else if (status == 0xF8U || status == 0xFAU || status == 0xFBU || status == 0xFCU) {
            return;
        }
    }

    // Data-driven Controller Dispatcher
    MidiDispatcher::instance().dispatch(status, data1, data2);
}

void clock_sender_loop()
{
    timeBeginPeriod(1);
    auto next_tick_tp = std::chrono::steady_clock::now();
    bool was_sending = false;

    while (g_clock_thread_running.load(std::memory_order_relaxed)) {
        bool has_target = false;
        if (g_clock_send_enabled.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(g_midi_out_mutex);
            has_target = (g_clock_out != nullptr || g_midi_out != nullptr);
        }

        if (!has_target) {
            was_sending = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }

        double eff_bpm = 128.0;
        if (DeckPair *decks = vdj_decks()) {
            eff_bpm = decks->effectiveMasterBpm();
        } else if (DeckPlayer *deck = vj_active_deck()) {
            eff_bpm = deck->effectiveBpm();
        }
        if (eff_bpm < 30.0 || eff_bpm > 300.0) {
            eff_bpm = 128.0;
        }

        const auto tick_interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double, std::micro>(60000000.0 / (eff_bpm * 24.0)));

        const auto now_tp = std::chrono::steady_clock::now();
        if (!was_sending || (now_tp - next_tick_tp) > std::chrono::milliseconds(100)) {
            next_tick_tp = now_tp;
            was_sending = true;
        }

        send_clock_byte(0xF8U);
        next_tick_tp += tick_interval;

        while (std::chrono::steady_clock::now() < next_tick_tp &&
               g_clock_thread_running.load(std::memory_order_relaxed)) {
            const auto remaining_us = std::chrono::duration_cast<std::chrono::microseconds>(
                next_tick_tp - std::chrono::steady_clock::now()).count();
            if (remaining_us > 2000) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else {
                std::this_thread::yield();
            }
        }
    }

    timeEndPeriod(1);
}

void feedback_sender_loop()
{
    int refresh_counter = 0;
    int keepalive_counter = 0;
    while (g_feedback_thread_running.load(std::memory_order_relaxed)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));

        // Tick Kaoss FX manager for watchdog auto-reset and smooth parameter decay (25 Hz)
        KaossFxManager::instance().tick(0.040f);

        // Automatic audio keep-alive for Korg KAOSS DJ hardware to prevent standby / sleep
        if (g_is_kaoss_hardware.load(std::memory_order_relaxed)) {
            if (!g_controller_audio_keepalive.isRunning()) {
                keepalive_counter++;
                if (keepalive_counter >= 50) { // retry open every ~2 seconds
                    keepalive_counter = 0;
                    g_controller_audio_keepalive.open("kaoss");
                }
            } else {
                static const std::vector<float> zero_buf(192, 0.0f);
                g_controller_audio_keepalive.writeFrames(zero_buf.data(), zero_buf.data(), zero_buf.size());
            }
        }

        if (!g_connected.load(std::memory_order_relaxed) || !g_midi_out) {
            continue;
        }
        refresh_counter++;
        const bool force_refresh = (refresh_counter >= 40);
        if (force_refresh) refresh_counter = 0;
        MidiDispatcher::instance().sendFeedback(force_refresh);
    }
}

} // namespace

void vdj_midi_init()
{
    if (g_midi_in)
        return;

    g_connected.store(false, std::memory_order_relaxed);
    g_device_name[0] = '\0';

    const UINT device_count = midiInGetNumDevs();
    UINT target_device_id = MIDI_MAPPER;
    bool found_target = false;

    const auto &cfg = SettingsDialog::config();
    const QString saved_in_dev = cfg.midi_input_device;

    // 1. Try to open the explicitly configured MIDI input device first
    if (!saved_in_dev.isEmpty()) {
        for (UINT device_id = 0; device_id < device_count; ++device_id) {
            MIDIINCAPSA capabilities = {};
            if (midiInGetDevCapsA(device_id, &capabilities, sizeof(capabilities)) == MMSYSERR_NOERROR) {
                if (saved_in_dev == QString::fromStdString(capabilities.szPname) ||
                    saved_in_dev == QString::fromLocal8Bit(capabilities.szPname)) {
                    target_device_id = device_id;
                    found_target = true;
                    std::strncpy(g_device_name, capabilities.szPname, sizeof(g_device_name) - 1);
                    g_device_name[sizeof(g_device_name) - 1] = '\0';
                    break;
                }
            }
        }
    }

    // 2. If not found or empty, search for known DJ controllers (Kaoss, Traktor, Pioneer, etc.)
    if (!found_target) {
        for (UINT device_id = 0; device_id < device_count; ++device_id) {
            MIDIINCAPSA capabilities = {};

            if (midiInGetDevCapsA(
                    device_id, &capabilities, sizeof(capabilities)) != MMSYSERR_NOERROR) {
                continue;
            }

            if (is_target_device(capabilities.szPname)) {
                target_device_id = device_id;
                found_target = true;
                std::strncpy(
                    g_device_name,
                    capabilities.szPname,
                    sizeof(g_device_name) - 1);
                g_device_name[sizeof(g_device_name) - 1] = '\0';
                break;
            }
        }
    }

    if (!found_target && device_count > 0) {
        MIDIINCAPSA capabilities = {};
        if (midiInGetDevCapsA(0, &capabilities, sizeof(capabilities)) == MMSYSERR_NOERROR) {
            target_device_id = 0;
            found_target = true;
            std::strncpy(
                g_device_name,
                capabilities.szPname,
                sizeof(g_device_name) - 1);
            g_device_name[sizeof(g_device_name) - 1] = '\0';
        }
    }

    if (found_target) {
        MMRESULT result = midiInOpen(
            &g_midi_in,
            target_device_id,
            reinterpret_cast<DWORD_PTR>(midi_in_proc),
            0,
            CALLBACK_FUNCTION);

        if (result == MMSYSERR_NOERROR) {
            result = midiInStart(g_midi_in);
            if (result == MMSYSERR_NOERROR) {
                g_connected.store(true, std::memory_order_relaxed);
                blog(LOG_INFO, "[obs-vj-deck] MIDI connected: %s (id: %u)", g_device_name, target_device_id);
            } else {
                midiInClose(g_midi_in);
                g_midi_in = nullptr;
                g_device_name[0] = '\0';
            }
        }
    }

    // Initialize active profile based on saved preset or detected hardware
    const QString preset = cfg.active_preset.toLower();
    std::string dev_lower = lowercase(g_device_name);
    if (preset.contains("kaoss") || dev_lower.find("kaoss") != std::string::npos) {
        g_is_kaoss_hardware.store(true, std::memory_order_relaxed);
        g_controller_audio_keepalive.open("kaoss");
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createKorgKaossDJ());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Korg Kaoss DJ mapping profile and activated audio keepalive");
    } else if (preset.contains("400")) {
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createPioneerDDJ400());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Pioneer DDJ-400 mapping profile");
    } else if (preset.contains("flx4")) {
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createPioneerDDJFLX4());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Pioneer DDJ-FLX4 mapping profile");
    } else if (preset.contains("mixtrack")) {
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createNumarkMixtrackPro());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Numark Mixtrack mapping profile");
    } else if (preset.contains("inpulse")) {
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createHerculesInpulse300());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Hercules Inpulse 300 mapping profile");
    } else {
        MidiDispatcher::instance().setProfile(MidiControllerProfile::createTraktorS2MK3());
        blog(LOG_INFO, "[obs-vj-deck] Loaded Traktor S2 MK3 mapping profile");
    }

    // Auto-connect to appropriate MIDI OUT device (saved preference -> match input device -> known DJ target)
    const QString saved_out_dev = cfg.midi_output_device;
    const UINT out_count = midiOutGetNumDevs();
    bool found_out = false;

    if (!saved_out_dev.isEmpty()) {
        for (UINT i = 0; i < out_count; ++i) {
            MIDIOUTCAPSA caps = {};
            if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
                if (saved_out_dev == QString::fromStdString(caps.szPname) ||
                    saved_out_dev == QString::fromLocal8Bit(caps.szPname)) {
                    vdj_midi_open_output_device(static_cast<int>(i));
                    found_out = true;
                    break;
                }
            }
        }
    }

    if (!found_out && g_device_name[0] != '\0') {
        const std::string in_lower = lowercase(g_device_name);
        for (UINT i = 0; i < out_count; ++i) {
            MIDIOUTCAPSA caps = {};
            if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
                const std::string out_lower = lowercase(caps.szPname);
                if ((out_lower.find("kaoss") != std::string::npos && in_lower.find("kaoss") != std::string::npos) ||
                    out_lower == in_lower) {
                    vdj_midi_open_output_device(static_cast<int>(i));
                    found_out = true;
                    break;
                }
            }
        }
    }

    if (!found_out) {
        for (UINT i = 0; i < out_count; ++i) {
            MIDIOUTCAPSA caps = {};
            if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
                if (is_target_device(caps.szPname)) {
                    vdj_midi_open_output_device(static_cast<int>(i));
                    found_out = true;
                    break;
                }
            }
        }
    }

    // Apply dedicated Clock IN / OUT devices if configured
    vdj_midi_open_clock_input_device_by_name(cfg.midi_clock_input_device.toStdString());
    vdj_midi_open_clock_output_device_by_name(cfg.midi_clock_output_device.toStdString());

    g_clock_thread_running.store(true, std::memory_order_relaxed);
    g_clock_thread = std::thread(clock_sender_loop);

    g_feedback_thread_running.store(true, std::memory_order_relaxed);
    g_feedback_thread = std::thread(feedback_sender_loop);
}

void vdj_midi_shutdown()
{
    if (g_clock_send_enabled.exchange(false, std::memory_order_relaxed)) {
        send_clock_byte(0xFCU); // Send clean MIDI Stop on shutdown
    }
    g_connected.store(false, std::memory_order_relaxed);
    g_clock_thread_running.store(false, std::memory_order_relaxed);
    g_feedback_thread_running.store(false, std::memory_order_relaxed);

    if (g_clock_thread.joinable())
        g_clock_thread.join();

    if (g_feedback_thread.joinable())
        g_feedback_thread.join();

    {
        std::lock_guard<std::mutex> lock(g_midi_in_mutex);
        close_clock_in_locked();
        g_desired_clock_in_name.clear();
        g_main_in_handles_clock.store(true, std::memory_order_relaxed);
        if (g_midi_in) {
            midiInStop(g_midi_in);
            midiInReset(g_midi_in);
            midiInClose(g_midi_in);
            g_midi_in = nullptr;
        }
        g_device_name[0] = '\0';
    }
    reset_clock_rx_state();

    {
        std::lock_guard<std::mutex> lock(g_midi_out_mutex);
        close_clock_out_locked();
        g_desired_clock_out_name.clear();
        if (g_midi_out) {
            midiOutReset(g_midi_out);
            midiOutClose(g_midi_out);
            g_midi_out = nullptr;
        }
        g_current_out_device_id = -1;
        g_out_device_name[0] = '\0';
    }

    g_controller_audio_keepalive.close();
    g_is_kaoss_hardware.store(false, std::memory_order_relaxed);
}

bool vdj_midi_is_connected()
{
    return g_connected.load(std::memory_order_relaxed);
}

const char *vdj_midi_get_device_name()
{
    return g_device_name;
}

void vdj_midi_set_clock_send(bool enable)
{
    const bool prev = g_clock_send_enabled.exchange(enable, std::memory_order_relaxed);
    if (enable && !prev) {
        send_clock_byte(0xFAU); // MIDI Start
    } else if (!enable && prev) {
        send_clock_byte(0xFCU); // MIDI Stop
    }
}

bool vdj_midi_is_clock_send()
{
    return g_clock_send_enabled.load(std::memory_order_relaxed);
}

bool vdj_midi_open_clock_input_device_by_name(const std::string &name)
{
    std::lock_guard<std::mutex> lock(g_midi_in_mutex);
    if (g_desired_clock_in_name != name) {
        reset_clock_rx_state();
    }
    g_desired_clock_in_name = name;
    reconcile_clock_input_locked();
    return g_main_in_handles_clock.load(std::memory_order_relaxed) ? (g_midi_in != nullptr) : (g_clock_in != nullptr);
}

bool vdj_midi_open_clock_output_device_by_name(const std::string &name)
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);
    g_desired_clock_out_name = name;
    reconcile_clock_output_locked();
    return (g_clock_out != nullptr) || (g_midi_out != nullptr && (name.empty() || name == g_out_device_name));
}

bool vdj_midi_is_clock_in_receiving()
{
    const int64_t last_ms = g_last_ext_clock_ms.load(std::memory_order_relaxed);
    if (last_ms <= 0)
        return false;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return (now_ms - last_ms) < 1500;
}

double vdj_midi_get_clock_in_bpm()
{
    return g_ext_clock_bpm.load(std::memory_order_relaxed);
}

std::string vdj_midi_get_clock_in_device_name()
{
    std::lock_guard<std::mutex> lock(g_midi_in_mutex);
    if (g_clock_in && g_clock_in_name[0] != '\0')
        return std::string(g_clock_in_name);
    if (g_midi_in && g_main_in_handles_clock.load(std::memory_order_relaxed) && g_device_name[0] != '\0')
        return std::string(g_device_name);
    return {};
}

bool vdj_midi_is_clock_out_connected()
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);
    if (g_clock_out != nullptr)
        return true;
    if (g_midi_out != nullptr && (g_desired_clock_out_name.empty() || g_desired_clock_out_name == g_out_device_name))
        return true;
    return false;
}

std::string vdj_midi_get_clock_out_device_name()
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);
    if (g_clock_out && g_clock_out_name[0] != '\0')
        return std::string(g_clock_out_name);
    if (g_midi_out && (g_desired_clock_out_name.empty() || g_desired_clock_out_name == g_out_device_name) &&
        g_out_device_name[0] != '\0')
        return std::string(g_out_device_name);
    return {};
}

std::vector<std::string> vdj_midi_get_input_devices()
{
    std::vector<std::string> devices;
    const UINT count = midiInGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIINCAPSA caps = {};
        if (midiInGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            devices.push_back(caps.szPname);
        }
    }
    return devices;
}

bool vdj_midi_open_input_device(int device_id)
{
    std::lock_guard<std::mutex> lock(g_midi_in_mutex);

    if (device_id < 0 || device_id >= static_cast<int>(midiInGetNumDevs()))
        return false;

    MIDIINCAPSA caps = {};
    if (midiInGetDevCapsA(static_cast<UINT>(device_id), &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
        if (g_midi_in && g_connected.load(std::memory_order_relaxed) &&
            std::strncmp(g_device_name, caps.szPname, sizeof(g_device_name)) == 0) {
            // Already connected to this exact input device, no teardown needed
            return true;
        }
    }

    // If dedicated Clock IN currently holds this exact device, release it first so midiInOpen succeeds
    if (g_clock_in && std::strncmp(g_clock_in_name, caps.szPname, sizeof(g_clock_in_name)) == 0) {
        close_clock_in_locked();
    }

    if (g_midi_in) {
        midiInStop(g_midi_in);
        midiInReset(g_midi_in);
        midiInClose(g_midi_in);
        g_midi_in = nullptr;
    }

    g_connected.store(false, std::memory_order_relaxed);
    g_device_name[0] = '\0';

    std::strncpy(g_device_name, caps.szPname, sizeof(g_device_name) - 1);
    g_device_name[sizeof(g_device_name) - 1] = '\0';

    MMRESULT result = midiInOpen(
        &g_midi_in,
        static_cast<UINT>(device_id),
        reinterpret_cast<DWORD_PTR>(midi_in_proc),
        0,
        CALLBACK_FUNCTION);

    if (result == MMSYSERR_NOERROR) {
        result = midiInStart(g_midi_in);
        if (result == MMSYSERR_NOERROR) {
            g_connected.store(true, std::memory_order_relaxed);
            blog(LOG_INFO, "[obs-vj-deck] MIDI switched to input device: %s", g_device_name);

            std::string d_lower = lowercase(g_device_name);
            if (d_lower.find("kaoss") != std::string::npos) {
                g_is_kaoss_hardware.store(true, std::memory_order_relaxed);
                if (!g_controller_audio_keepalive.isRunning()) {
                    g_controller_audio_keepalive.open("kaoss");
                }
            } else {
                g_is_kaoss_hardware.store(false, std::memory_order_relaxed);
                g_controller_audio_keepalive.close();
            }
            reconcile_clock_input_locked();
            return true;
        } else {
            midiInClose(g_midi_in);
            g_midi_in = nullptr;
            g_device_name[0] = '\0';
        }
    }
    reconcile_clock_input_locked();
    return false;
}

std::vector<std::string> vdj_midi_get_output_devices()
{
    std::vector<std::string> devices;
    const UINT count = midiOutGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIOUTCAPSA caps = {};
        if (midiOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            devices.push_back(caps.szPname);
        }
    }
    return devices;
}

bool vdj_midi_open_output_device(int device_id)
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);

    if (device_id < 0 || device_id >= static_cast<int>(midiOutGetNumDevs())) {
        if (g_midi_out) {
            midiOutReset(g_midi_out);
            midiOutClose(g_midi_out);
            g_midi_out = nullptr;
        }
        g_current_out_device_id = -1;
        g_out_device_name[0] = '\0';
        reconcile_clock_output_locked();
        return false;
    }

    MIDIOUTCAPSA caps = {};
    if (midiOutGetDevCapsA(static_cast<UINT>(device_id), &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
        if (g_midi_out && g_current_out_device_id == device_id &&
            std::strncmp(g_out_device_name, caps.szPname, sizeof(g_out_device_name)) == 0) {
            // Already connected to this exact output device, no teardown needed
            return true;
        }
    }

    // If dedicated Clock OUT currently holds this exact device, release it first
    if (g_clock_out && std::strncmp(g_clock_out_name, caps.szPname, sizeof(g_clock_out_name)) == 0) {
        close_clock_out_locked();
    }

    if (g_midi_out) {
        midiOutReset(g_midi_out);
        midiOutClose(g_midi_out);
        g_midi_out = nullptr;
    }

    g_current_out_device_id = -1;
    g_out_device_name[0] = '\0';

    MMRESULT res = midiOutOpen(&g_midi_out, static_cast<UINT>(device_id), 0, 0, CALLBACK_NULL);
    if (res == MMSYSERR_NOERROR) {
        g_current_out_device_id = device_id;
        std::strncpy(g_out_device_name, caps.szPname, sizeof(g_out_device_name) - 1);
        g_out_device_name[sizeof(g_out_device_name) - 1] = '\0';
        blog(LOG_INFO, "[obs-vj-deck] MIDI output connected: %s (id: %d)", g_out_device_name, device_id);
        reconcile_clock_output_locked();
        return true;
    }
    reconcile_clock_output_locked();
    return false;
}

void vdj_midi_set_profile(const MidiControllerProfile &p)
{
    MidiDispatcher::instance().setProfile(p);
}

MidiControllerProfile vdj_midi_get_profile()
{
    return MidiDispatcher::instance().activeProfile();
}

void vdj_midi_start_learn(MidiAction action, int deck)
{
    MidiDispatcher::instance().startLearn(action, deck);
}

void vdj_midi_cancel_learn()
{
    MidiDispatcher::instance().cancelLearn();
}

bool vdj_midi_is_learning()
{
    return MidiDispatcher::instance().isLearning();
}

void vdj_midi_send_short_msg(uint8_t status, uint8_t data1, uint8_t data2)
{
    std::lock_guard<std::mutex> lock(g_midi_out_mutex);
    if (!g_midi_out)
        return;
    const DWORD packed = static_cast<DWORD>(status) |
                         (static_cast<DWORD>(data1) << 8U) |
                         (static_cast<DWORD>(data2) << 16U);
    midiOutShortMsg(g_midi_out, packed);
}


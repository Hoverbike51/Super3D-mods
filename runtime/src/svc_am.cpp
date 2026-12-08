// am services (appletOE): application proxy, focus/operation-mode state, launch parameters.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string_view>

#include "imgui.h"
#include "ipc.h"
#include "overlay/overlay.h"
#include "platform.h"
#include "svc_am.h"
#if NX_GAME_LIBRARY
#include "launcher/game_version.h"
#endif

namespace nx {

namespace {
std::atomic<int> g_internal_resolution_preset{0};
std::atomic<int> g_game_language{0};
std::atomic<uint32_t> g_native_width{1920};  // preset 6: equivalent 16:9 width from the window's or screen's size
std::atomic<uint32_t> g_native_display_width{1920};
std::atomic<uint32_t> g_native_display_height{1080};
}

void set_internal_resolution_preset(int preset) {
    if (preset < 0) preset = 0;
    if (preset > 9) preset = 9;
    g_internal_resolution_preset.store(preset, std::memory_order_relaxed);
}

int internal_resolution_preset() { return g_internal_resolution_preset.load(std::memory_order_relaxed); }

float internal_resolution_scale() {
    // 0: original, 1: 720p, 2: 900p, 3: 1080p, 4: 1440p, 5: 2160p, 6: native, 7: 540p, 8: 480p, 9: 360p
    static constexpr float scales[] = {1.0f, 2.0f / 3.0f, 5.0f / 6.0f, 1.0f, 4.0f / 3.0f, 2.0f, 0.0f,
                                       0.5f, 854.0f / 1920.0f, 1.0f / 3.0f};
    const int p = g_internal_resolution_preset.load(std::memory_order_relaxed);
    return p == 6 ? float(g_native_width.load(std::memory_order_relaxed)) / 1920.0f : scales[p];
}

uint32_t internal_resolution_target_width() {
    // 5: 3840 (4K); 6: Native; 7..9: 540p, 480p, 360p (appended to preserve saved 0..6 indices).
    static constexpr uint32_t widths[] = {0, 1280, 1600, 1920, 2560, 3840, 0, 960, 854, 640};
    const int p = g_internal_resolution_preset.load(std::memory_order_relaxed);
    return p == 6 ? g_native_width.load(std::memory_order_relaxed) : widths[p];
}

void set_native_render_width(uint32_t width) {
    if (width >= 640 && width <= 7680) {
        g_native_width.store(width, std::memory_order_relaxed);
        g_native_display_width.store(width, std::memory_order_relaxed);
    }
}

void set_native_render_size(uint32_t width, uint32_t height) {
    if (width >= 640 && width <= 7680 && height >= 360 && height <= 4320) {
        g_native_display_width.store(width, std::memory_order_relaxed);
        g_native_display_height.store(height, std::memory_order_relaxed);
        const uint32_t eq169 = uint32_t(std::lround(double(height) * 16.0 / 9.0));
        const uint32_t effective = std::clamp(std::min(width, eq169), 640u, 7680u);
        g_native_width.store(effective, std::memory_order_relaxed);
    } else {
        set_native_render_width(width);
    }
}

void native_display_size(uint32_t& width, uint32_t& height) {
    width = g_native_display_width.load(std::memory_order_relaxed);
    height = g_native_display_height.load(std::memory_order_relaxed);
}

void set_game_language(int language) {
    if (language < 0) language = 0;
    if (language > 17) language = 17;
    g_game_language.store(language, std::memory_order_relaxed);
}

uint64_t game_language_code() {
    static constexpr const char* codes[] = {
        "en-US", "it", "de", "fr", "pt-BR", "es", "ko", "ja", "nl", "ru", "zh-Hans", "zh-Hant",
        "pt", "es-419", "fr-CA", "en-GB", "th", "pl",
    };
    int language = g_game_language.load(std::memory_order_relaxed);
#if defined(NX_GAME_NAME)
    if ((std::strcmp(NX_GAME_NAME, "sm3dw") == 0 || std::strcmp(NX_GAME_NAME, "super3d") == 0) && (language == 4 || language >= 16)) language = 0;
#endif
    const char* selected = codes[language >= 0 && language < int(std::size(codes)) ? language : 0];
    uint64_t code = 0;
    std::memcpy(&code, selected, std::strlen(selected));
    return code;
}

namespace {

constexpr uint32_t kAmNoMessage = 0x680;  // am error 3
constexpr uint32_t kMsgFocusStateChanged = 15;
constexpr uint32_t kMsgOperationModeChanged = 30;
constexpr uint32_t kMsgPerformanceModeChanged = 31;

struct AppletState {
    std::deque<uint32_t> messages{kMsgFocusStateChanged, kMsgOperationModeChanged, kMsgPerformanceModeChanged};
    std::shared_ptr<EventState> message_event = std::make_shared<EventState>();
};

AppletState& applet() {
    static AppletState s;
    return s;
}

uint32_t event_handle(std::shared_ptr<EventState> st) {
    auto e = std::make_shared<KEvent>();
    e->state = std::move(st);
    return handle_add(e);
}

std::shared_ptr<Service> svc(const char* name, std::function<void(Service&)> setup) {
    auto s = std::make_shared<Service>(name);
    setup(*s);
    return s;
}

std::shared_ptr<Service> common_state_getter() {
    return svc("ICommonStateGetter", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) {  // GetEventHandle
            applet().message_event->signaled = !applet().messages.empty();
            c.out_copy.push_back(event_handle(applet().message_event));
            return 0u;
        };
        s.cmds[1] = [](IpcCtx& c) {  // ReceiveMessage
            auto& a = applet();
            if (a.messages.empty()) {
                a.message_event->signaled = false;
                return kAmNoMessage;
            }
            c.push<uint32_t>(a.messages.front());
            a.messages.pop_front();
            if (a.messages.empty()) a.message_event->signaled = false;
            return 0u;
        };
        // NX_HANDHELD=1: handheld mode, so the game renders for 1280x720 (a lighter GPU load) instead of docked 1080p.
        static const bool handheld = std::getenv("NX_HANDHELD") != nullptr;
        s.cmds[5] = [](IpcCtx& c) { c.push<uint8_t>(handheld ? 0 : 1); return 0u; };   // GetOperationMode
        s.cmds[6] = [](IpcCtx& c) { c.push<uint32_t>(handheld ? 0 : 1); return 0u; };  // GetPerformanceMode
        s.cmds[9] = [](IpcCtx& c) { c.push<uint8_t>(1); return 0u; };   // GetCurrentFocusState: in focus
        s.cmds[60] = [](IpcCtx& c) {  // GetDefaultDisplayResolution
            int preset = g_internal_resolution_preset.load(std::memory_order_relaxed);
            if (preset < 0 || preset > 9) preset = 0;
            static constexpr uint32_t widths[] = {1920, 1280, 1600, 1920, 2560, 3840, 0, 960, 854, 640};
            static constexpr uint32_t heights[] = {1080, 720, 900, 1080, 1440, 2160, 0, 540, 480, 360};
            uint32_t width = 0;
            uint32_t height = 0;
            if (preset == 6) {
                width = g_native_width.load(std::memory_order_relaxed);
                if (!width) width = 1920;
                height = std::max(360u, uint32_t(std::lround(double(width) * 9.0 / 16.0)));
            } else if (preset == 0) {
                width = handheld ? 1280 : 1920;
                height = handheld ? 720 : 1080;
            } else {
                width = widths[preset];
                height = heights[preset];
            }
            // Optional Hor+ experiment: widen guest-side culling/camera resolution to match the host aspect ratio.
            // This is opt-in because ultrawide behavior still needs testing on a physical ultrawide display.
            static const bool wide_guest_resolution = std::getenv("NX_WONDER_WIDE_GUEST_RES") != nullptr;
            if (wide_guest_resolution) {
                uint32_t host_width = 0, host_height = 0;
                plat::window_size(host_width, host_height);
                if (host_width && host_height) {
                    const uint32_t wide_width = uint32_t((uint64_t(height) * host_width + host_height / 2) / host_height);
                    if (uint64_t(wide_width) * 9 >= uint64_t(height) * 16) {
                        width = wide_width;
                        static uint32_t logged_width = 0, logged_height = 0;
                        if (logged_width != width || logged_height != height) {
                            log("am: experimental wide guest resolution %ux%u (host %ux%u)", width, height,
                                host_width, host_height);
                            logged_width = width;
                            logged_height = height;
                        }
                    }
                }
            }
            static int logged_preset = -1;
            static uint32_t logged_res_w = 0, logged_res_h = 0;
            if (logged_preset != preset || logged_res_w != width || logged_res_h != height) {
                log("am: GetDefaultDisplayResolution preset %d -> %ux%u", preset, width, height);
                logged_preset = preset;
                logged_res_w = width;
                logged_res_h = height;
            }
            c.push<uint32_t>(width);
            c.push<uint32_t>(height);
            return 0u;
        };
        s.cmds[61] = [](IpcCtx& c) {  // GetDefaultDisplayResolutionChangeEvent
            c.out_copy.push_back(event_handle(std::make_shared<EventState>()));
            return 0u;
        };
    });
}

std::shared_ptr<Service> self_controller() {
    return svc("ISelfController", [](Service& s) {
        s.cmds[9] = [](IpcCtx& c) {  // GetLibraryAppletLaunchableEvent
            auto e = std::make_shared<EventState>();
            e->signaled = true;
            c.out_copy.push_back(event_handle(std::move(e)));
            return 0u;
        };
        s.cmds[40] = [](IpcCtx& c) { c.push<uint64_t>(1); return 0u; };  // CreateManagedDisplayLayer
        s.cmds[0] = [](IpcCtx&) { return 0u; };                             // Exit
        s.cmds[62] = [](IpcCtx&) { return 0u; };                            // SetIdleTimeDetectionExtension
        for (uint32_t cmd : {19u, 50u, 71u, 110u})                           // AccumulatedSuspendedTickChangedEvent etc.
            s.cmds[cmd] = [](IpcCtx& c) {
                c.out_copy.push_back(event_handle(std::make_shared<EventState>()));
                return 0u;
            };
    });
}

std::shared_ptr<Service> window_controller() {
    return svc("IWindowController", [](Service& s) {
        s.cmds[1] = [](IpcCtx& c) { c.push<uint64_t>(0x51); return 0u; };  // GetAppletResourceUserId
    });
}

std::shared_ptr<Service> application_functions() {
    return svc("IApplicationFunctions", [](Service& s) {
        s.cmds[1] = [](IpcCtx& c) {  // PopLaunchParameter(kind): the preselected user, once
            static bool popped = false;
            if (c.arg<uint32_t>(0) != 2 || popped) return 0x2A80u;
            popped = true;
            c.push_object(preselected_user_storage());
            return 0u;
        };
        s.cmds[20] = [](IpcCtx& c) { c.push<uint64_t>(0); return 0u; };  // EnsureSaveData
        s.cmds[21] = [](IpcCtx& c) {                                      // GetDesiredLanguage
            const uint64_t code = game_language_code();
            static uint64_t logged_code = 0;
            if (logged_code != code) {
                char selected[9] = {};
                std::memcpy(selected, &code, sizeof code);
                log("oe: GetDesiredLanguage -> %s", selected);
                logged_code = code;
            }
            c.push<uint64_t>(code);
            return 0u;
        };
        s.cmds[23] = [](IpcCtx& c) {  // GetDisplayVersion -> nn::oe::DisplayVersion { char name[16]; }
            static const std::string ver = []() -> std::string {
#if NX_GAME_LIBRARY
                const std::string root = plat::data_root();
                const std::filesystem::path p(
                    std::u8string_view(reinterpret_cast<const char8_t*>(root.data()), root.size()));
                const auto info = launcher::inspect_output_dir(p, "", "");
                if (!info.installed_version.empty() && info.installed_version.size() < 16)
                    return info.installed_version;
#endif
                return "1.0.0";
            }();
            char out[16] = {};
            std::memcpy(out, ver.data(), std::min(ver.size(), sizeof(out) - 1));
            for (char ch : out) c.push<char>(ch);
            static bool logged = false;
            if (!logged) {
                logged = true;
                log("oe: GetDisplayVersion -> %s", out);
            }
            return 0u;
        };
        s.cmds[40] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // NotifyRunning
        s.cmds[50] = [](IpcCtx& c) {                                     // GetPseudoDeviceId
            c.push<uint64_t>(0x1234);
            c.push<uint64_t>(0x5678);
            return 0u;
        };
        s.cmds[130] = [](IpcCtx& c) {  // GetGpuErrorDetectedSystemEvent
            c.out_copy.push_back(event_handle(std::make_shared<EventState>()));
            return 0u;
        };
        s.cmds[210] = [](IpcCtx&) { return 0u; };  // UnsetGameCardEject... (stub)
    });
}

std::shared_ptr<Service> application_proxy() {
    return svc("IApplicationProxy", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(common_state_getter()); return 0u; };
        s.cmds[1] = [](IpcCtx& c) { c.push_object(self_controller()); return 0u; };
        s.cmds[2] = [](IpcCtx& c) { c.push_object(window_controller()); return 0u; };
        s.cmds[3] = [](IpcCtx& c) { c.push_object(std::make_shared<Service>("IAudioController")); return 0u; };
        s.cmds[4] = [](IpcCtx& c) { c.push_object(std::make_shared<Service>("IDisplayController")); return 0u; };
        s.cmds[10] = [](IpcCtx& c) { c.push_object(std::make_shared<Service>("IProcessWindingController")); return 0u; };
        s.cmds[11] = [](IpcCtx& c) { c.push_object(std::make_shared<Service>("ILibraryAppletCreator")); return 0u; };
        s.cmds[20] = [](IpcCtx& c) { c.push_object(application_functions()); return 0u; };
        s.cmds[1000] = [](IpcCtx& c) { c.push_object(std::make_shared<Service>("IDebugFunctions")); return 0u; };
    });
}

ServiceRegistrar reg_applet_oe("appletOE", [] {
    return svc("appletOE", [](Service& s) {
        s.cmds[0] = [](IpcCtx& c) { c.push_object(application_proxy()); return 0u; };  // OpenApplicationProxy
    });
});

// nn::swkbd::InlineKeyboard: Dear ImGui modal input for text/password prompts (e.g., SM3DW room password).
struct SwkbdState {
    std::mutex mu;
    bool active = false;
    bool focus_next = false;
    bool pending_enter = false;
    bool pending_cancel = false;
    bool use_utf8 = false;
    bool shift = false;
    int cursor_row = 0;
    int cursor_col = 0;
    uint32_t keyboard_mode = 0;
    int32_t min_len = 0;
    int32_t max_len = 32;
    int32_t password_mode = 0;
    bool show_password = false;
    std::string header;
    std::string subtext;
    std::string guide;
    char input_buf[512]{};
    std::string result_text;

    uint64_t cb_moved = 0;
    uint64_t cb_enter = 0;
    uint64_t cb_changed = 0;
    uint64_t cb_cancel = 0;
    uint64_t cb_finished = 0;
};

SwkbdState g_swkbd;
uint64_t g_swkbd_guest_buf = 0;

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(char(cp));
    } else if (cp < 0x800) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
}

std::string read_guest_utf16(uint64_t addr, size_t max_units) {
    std::string out;
    if (!addr) return out;
    for (size_t i = 0; i < max_units; ++i) {
        const uint16_t u = ld<uint16_t>(addr + i * 2);
        if (u == 0) break;
        if (u >= 0xD800 && u <= 0xDBFF && i + 1 < max_units) {
            const uint16_t u2 = ld<uint16_t>(addr + (i + 1) * 2);
            if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                const uint32_t cp = 0x10000u + (((uint32_t(u) - 0xD800u) << 10) | (uint32_t(u2) - 0xDC00u));
                append_utf8(out, cp);
                ++i;
                continue;
            }
        }
        append_utf8(out, u);
    }
    return out;
}

std::string read_guest_utf8(uint64_t addr, size_t max_bytes) {
    std::string out;
    if (!addr) return out;
    for (size_t i = 0; i < max_bytes; ++i) {
        const uint8_t b = ld<uint8_t>(addr + i);
        if (b == 0) break;
        out.push_back(char(b));
    }
    return out;
}

int32_t write_guest_utf16(uint64_t dst_addr, size_t max_units, const std::string& utf8) {
    if (!dst_addr || max_units == 0) return 0;
    size_t count = 0;
    size_t i = 0;
    while (i < utf8.size() && count + 1 < max_units) {
        uint32_t cp = 0;
        const uint8_t b0 = uint8_t(utf8[i]);
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((b0 & 0x1F) << 6) | (uint8_t(utf8[i + 1]) & 0x3F);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((b0 & 0x0F) << 12) | ((uint8_t(utf8[i + 1]) & 0x3F) << 6) | (uint8_t(utf8[i + 2]) & 0x3F);
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
            cp = ((b0 & 0x07) << 18) | ((uint8_t(utf8[i + 1]) & 0x3F) << 12) |
                 ((uint8_t(utf8[i + 2]) & 0x3F) << 6) | (uint8_t(utf8[i + 3]) & 0x3F);
            i += 4;
        } else {
            cp = '?';
            i += 1;
        }
        if (cp < 0x10000) {
            st<uint16_t>(dst_addr + count * 2, uint16_t(cp));
            ++count;
        } else if (count + 2 < max_units) {
            cp -= 0x10000;
            st<uint16_t>(dst_addr + count * 2, uint16_t(0xD800u + (cp >> 10)));
            st<uint16_t>(dst_addr + (count + 1) * 2, uint16_t(0xDC00u + (cp & 0x3FFu)));
            count += 2;
        } else {
            break;
        }
    }
    st<uint16_t>(dst_addr + count * 2, 0);
    return int32_t(count);
}

void draw_swkbd_screen(float w, float h) {
    ImGui::GetBackgroundDrawList()->AddRectFilled({0, 0}, {w, h}, IM_COL32(0, 0, 0, 165));

    int32_t min_len = 0;
    int32_t max_len = 32;
    uint32_t keyboard_mode = 0;
    bool focus = false;
    {
        std::lock_guard lk(g_swkbd.mu);
        if (!g_swkbd.active) {
            overlay::set_screen(nullptr);
            return;
        }
        min_len = g_swkbd.min_len;
        max_len = g_swkbd.max_len;
        keyboard_mode = g_swkbd.keyboard_mode;
        focus = g_swkbd.focus_next;
        g_swkbd.focus_next = false;
    }

    const int32_t cap_len = std::clamp<int32_t>(max_len > 0 ? max_len : 32, 1, int32_t(sizeof(g_swkbd.input_buf) - 1));
    auto append_char = [&](char ch) {
        if (keyboard_mode == 1 && (ch < '0' || ch > '9')) return;
        const size_t len = std::strlen(g_swkbd.input_buf);
        if (int32_t(len) < cap_len) {
            g_swkbd.input_buf[len] = ch;
            g_swkbd.input_buf[len + 1] = '\0';
        }
    };
    auto backspace = [&]() {
        size_t len = std::strlen(g_swkbd.input_buf);
        while (len > 0 && (uint8_t(g_swkbd.input_buf[len - 1]) & 0xC0) == 0x80) --len;
        if (len > 0) --len;
        g_swkbd.input_buf[len] = '\0';
    };

    // Physical keyboard input alongside pad navigation.
    ImGuiIO& io = ImGui::GetIO();
    for (int i = 0; i < io.InputQueueCharacters.Size; ++i) {
        const ImWchar wc = io.InputQueueCharacters[i];
        if (wc >= 0x20 && wc < 0x7F) append_char(char(wc));
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace, true)) backspace();

    bool submit = ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter) ||
                  ImGui::IsKeyPressed(ImGuiKey_GamepadStart);
    bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadBack);

    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, true)) backspace();
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
        if (g_swkbd.input_buf[0] != '\0') backspace();
        else cancel = true;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp)) {
        if (keyboard_mode == 1) g_swkbd.input_buf[0] = '\0';
        else append_char(' ');
    }

    struct SwkbdText {
        const char* title_pass;
        const char* title_text;
        const char* hint_digits;
        const char* hint_text;
        const char* err_digits;
        const char* back;
        const char* clear;
        const char* cancel;
        const char* ok;
        const char* shift;
        const char* space;
        const char* pad_hint;
    };
    static constexpr SwkbdText kText[13] = {
        {"Enter Password", "Enter Text", "Enter a %d-digit password.",
         "Use D-Pad / Stick + A, or type with your keyboard.", "Password must be %d digits (%d/%d).",
         "Back", "Clear", "Cancel", "OK", "Shift", "Space",
         "Pad: D-Pad/Stick Move | A Key | Y/B Back | + OK | - Cancel"},
        {"Inserisci password", "Inserisci testo", "Inserisci una password di %d cifre.",
         "Usa D-Pad / Stick + A, oppure scrivi con la tastiera.", "La password deve avere %d cifre (%d/%d).",
         "Canc", "Pulisci", "Annulla", "OK", "Maiusc", "Spazio",
         "Pad: Croce/Stick Muovi | A Tasto | Y/B Canc | + OK | - Annulla"},
        {"Passwort eingeben", "Text eingeben", "%d-stelliges Passwort eingeben.",
         "Steuerkreuz / Stick + A nutzen oder ueber Tastatur eingeben.", "Das Passwort muss %d Ziffern haben (%d/%d).",
         "Zurück", "Leeren", "Abbrechen", "OK", "Umsch.", "Leer",
         "Pad: Kreuz/Stick | A Taste | Y/B Zurück | + OK | - Abbr."},
        {"Entrer le mot de passe", "Entrer le texte", "Entrez un mot de passe à %d chiffres.",
         "Croix / Stick + A, ou tapez au clavier.", "Le mot de passe doit contenir %d chiffres (%d/%d).",
         "Effacer", "Vider", "Annuler", "OK", "Maj", "Espace",
         "Manette : Croix/Stick | A Touche | Y/B Eff. | + OK | - Annuler"},
        {"Introducir contraseña", "Introducir texto", "Introduce una contraseña de %d dígitos.",
         "Usa cruceta / stick + A, o escribe con el teclado.", "La contraseña debe tener %d dígitos (%d/%d).",
         "Borrar", "Limpiar", "Cancelar", "OK", "Mayús", "Espacio",
         "Mando: Cruceta/Stick | A Tecla | Y/B Borrar | + OK | - Cancelar"},
        {"비밀번호 입력", "텍스트 입력", "%d자리 비밀번호를 입력하세요.",
         "십자 패드 / 스틱 + A 또는 키보드로 입력하세요.", "비밀번호는 %d자리여야 합니다 (%d/%d).",
         "지우기", "초기화", "취소", "확인", "Shift", "공백",
         "패드: 이동 | A 입력 | Y/B 지우기 | + 확인 | - 취소"},
        {"パスワード入力", "テキスト入力", "%d桁のパスワードを入力してください。",
         "十字ボタン / スティック + A、またはキーボードで入力。", "パスワードは%d桁にしてください (%d/%d)。",
         "戻る", "クリア", "キャンセル", "OK", "Shift", "空白",
         "パッド: 移動 | A 決定 | Y/B 削除 | + OK | - キャンセル"},
        {"إدخال كلمة المرور", "إدخال النص", "أدخل كلمة مرور من %d أرقام.",
         "استخدم الأسهم / العصا + A أو اكتب بلوحة المفاتيح.", "يجب أن تتكون كلمة المرور من %d أرقام (%d/%d).",
         "حذف", "مسح", "إلغاء", "موافق", "Shift", "مسافة",
         "يد التحكم: تحريك | A مفتاح | Y/B حذف | + موافق | - إلغاء"},
        {"Введите пароль", "Введите текст", "Введите пароль из %d цифр.",
         "Крестовина / стик + A или ввод с клавиатуры.", "Пароль должен состоять из %d цифр (%d/%d).",
         "Удалить", "Очистить", "Отмена", "OK", "Shift", "Пробел",
         "Геймпад: Крестовина/стик | A Ввод | Y/B Уд. | + OK | - Отмена"},
        {"Şifre Girin", "Metin Girin", "%d haneli bir şifre girin.",
         "Yön Tuşları / Çubuk + A veya klavye ile yazın.", "Şifre %d haneli olmalıdır (%d/%d).",
         "Sil", "Temizle", "İptal", "Tamam", "Shift", "Boşluk",
         "Kol: Yön/Çubuk | A Tuş | Y/B Sil | + Tamam | - İptal"},
        {"Wachtwoord invoeren", "Tekst invoeren", "Voer een wachtwoord van %d cijfers in.",
         "Gebruik D-Pad / Stick + A, of typ met het toetsenbord.", "Wachtwoord moet %d cijfers bevatten (%d/%d).",
         "Wissen", "Legen", "Annuleren", "OK", "Shift", "Spatie",
         "Controller: D-Pad/Stick | A Toets | Y/B Wis | + OK | - Annuleren"},
        {"输入密码", "输入文本", "请输入 %d 位数字密码。",
         "使用十字键 / 摇杆 + A，或使用键盘输入。", "密码必须为 %d 位数字 (%d/%d)。",
         "退格", "清空", "取消", "确定", "Shift", "空格",
         "手柄: 移动 | A 输入 | Y/B 退格 | + 确定 | - 取消"},
        {"輸入密碼", "輸入文字", "請輸入 %d 位數字密碼。",
         "使用十字鍵 / 搖桿 + A，或使用鍵盤輸入。", "密碼必須為 %d 位數字 (%d/%d)。",
         "退格", "清空", "取消", "確定", "Shift", "空格",
         "手把: 移動 | A 輸入 | Y/B 退格 | + 確定 | - 取消"},
    };
    const SwkbdText& txt = kText[std::clamp(overlay::menu_language(), 0, 12)];

    struct VKey {
        const char* label;
        float weight;
        enum Kind { Char, Backspace, Clear, Shift, Space, Cancel, Ok } kind;
        char ch;
    };

    const bool numeric = (keyboard_mode == 1);
    const VKey num_r0[] = {{"1", 1, VKey::Char, '1'}, {"2", 1, VKey::Char, '2'}, {"3", 1, VKey::Char, '3'}, {txt.back, 1.35f, VKey::Backspace, 0}};
    const VKey num_r1[] = {{"4", 1, VKey::Char, '4'}, {"5", 1, VKey::Char, '5'}, {"6", 1, VKey::Char, '6'}, {txt.clear, 1.35f, VKey::Clear, 0}};
    const VKey num_r2[] = {{"7", 1, VKey::Char, '7'}, {"8", 1, VKey::Char, '8'}, {"9", 1, VKey::Char, '9'}, {txt.cancel, 1.35f, VKey::Cancel, 0}};
    const VKey num_r3[] = {{"0", 3.0f, VKey::Char, '0'}, {txt.ok, 1.35f, VKey::Ok, 0}};

    const bool sh = g_swkbd.shift;
    const VKey qw_r0[] = {
        {"1", 1, VKey::Char, '1'}, {"2", 1, VKey::Char, '2'}, {"3", 1, VKey::Char, '3'}, {"4", 1, VKey::Char, '4'},
        {"5", 1, VKey::Char, '5'}, {"6", 1, VKey::Char, '6'}, {"7", 1, VKey::Char, '7'}, {"8", 1, VKey::Char, '8'},
        {"9", 1, VKey::Char, '9'}, {"0", 1, VKey::Char, '0'}, {"-", 1, VKey::Char, '-'}, {txt.back, 1.8f, VKey::Backspace, 0},
    };
    const VKey qw_r1[] = {
        {sh ? "Q" : "q", 1, VKey::Char, sh ? 'Q' : 'q'}, {sh ? "W" : "w", 1, VKey::Char, sh ? 'W' : 'w'},
        {sh ? "E" : "e", 1, VKey::Char, sh ? 'E' : 'e'}, {sh ? "R" : "r", 1, VKey::Char, sh ? 'R' : 'r'},
        {sh ? "T" : "t", 1, VKey::Char, sh ? 'T' : 't'}, {sh ? "Y" : "y", 1, VKey::Char, sh ? 'Y' : 'y'},
        {sh ? "U" : "u", 1, VKey::Char, sh ? 'U' : 'u'}, {sh ? "I" : "i", 1, VKey::Char, sh ? 'I' : 'i'},
        {sh ? "O" : "o", 1, VKey::Char, sh ? 'O' : 'o'}, {sh ? "P" : "p", 1, VKey::Char, sh ? 'P' : 'p'},
    };
    const VKey qw_r2[] = {
        {sh ? "A" : "a", 1, VKey::Char, sh ? 'A' : 'a'}, {sh ? "S" : "s", 1, VKey::Char, sh ? 'S' : 's'},
        {sh ? "D" : "d", 1, VKey::Char, sh ? 'D' : 'd'}, {sh ? "F" : "f", 1, VKey::Char, sh ? 'F' : 'f'},
        {sh ? "G" : "g", 1, VKey::Char, sh ? 'G' : 'g'}, {sh ? "H" : "h", 1, VKey::Char, sh ? 'H' : 'h'},
        {sh ? "J" : "j", 1, VKey::Char, sh ? 'J' : 'j'}, {sh ? "K" : "k", 1, VKey::Char, sh ? 'K' : 'k'},
        {sh ? "L" : "l", 1, VKey::Char, sh ? 'L' : 'l'}, {txt.shift, 1.8f, VKey::Shift, 0},
    };
    const VKey qw_r3[] = {
        {sh ? "Z" : "z", 1, VKey::Char, sh ? 'Z' : 'z'}, {sh ? "X" : "x", 1, VKey::Char, sh ? 'X' : 'x'},
        {sh ? "C" : "c", 1, VKey::Char, sh ? 'C' : 'c'}, {sh ? "V" : "v", 1, VKey::Char, sh ? 'V' : 'v'},
        {sh ? "B" : "b", 1, VKey::Char, sh ? 'B' : 'b'}, {sh ? "N" : "n", 1, VKey::Char, sh ? 'N' : 'n'},
        {sh ? "M" : "m", 1, VKey::Char, sh ? 'M' : 'm'}, {".", 1, VKey::Char, '.'},
        {"_", 1, VKey::Char, '_'}, {txt.space, 1.8f, VKey::Space, 0},
    };
    const VKey qw_r4[] = {{txt.cancel, 1.0f, VKey::Cancel, 0}, {txt.ok, 1.0f, VKey::Ok, 0}};

    struct VRow { const VKey* keys; int count; };
    const VRow num_rows[] = {{num_r0, 4}, {num_r1, 4}, {num_r2, 4}, {num_r3, 2}};
    const VRow qw_rows[] = {{qw_r0, 12}, {qw_r1, 10}, {qw_r2, 10}, {qw_r3, 10}, {qw_r4, 2}};
    const VRow* rows = numeric ? num_rows : qw_rows;
    const int num_row_count = numeric ? 4 : 5;

    g_swkbd.cursor_row = std::clamp(g_swkbd.cursor_row, 0, num_row_count - 1);
    g_swkbd.cursor_col = std::clamp(g_swkbd.cursor_col, 0, rows[g_swkbd.cursor_row].count - 1);

    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, true)) {
        const int n = rows[g_swkbd.cursor_row].count;
        g_swkbd.cursor_col = (g_swkbd.cursor_col + n - 1) % n;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, true)) {
        const int n = rows[g_swkbd.cursor_row].count;
        g_swkbd.cursor_col = (g_swkbd.cursor_col + 1) % n;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp, true)) {
        g_swkbd.cursor_row = (g_swkbd.cursor_row + num_row_count - 1) % num_row_count;
        g_swkbd.cursor_col = std::clamp(g_swkbd.cursor_col, 0, rows[g_swkbd.cursor_row].count - 1);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, true) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, true)) {
        g_swkbd.cursor_row = (g_swkbd.cursor_row + 1) % num_row_count;
        g_swkbd.cursor_col = std::clamp(g_swkbd.cursor_col, 0, rows[g_swkbd.cursor_row].count - 1);
    }

    auto trigger_key = [&](const VKey& k) {
        switch (k.kind) {
            case VKey::Char: append_char(k.ch); break;
            case VKey::Backspace: backspace(); break;
            case VKey::Clear: g_swkbd.input_buf[0] = '\0'; break;
            case VKey::Shift: g_swkbd.shift = !g_swkbd.shift; break;
            case VKey::Space: append_char(' '); break;
            case VKey::Cancel: cancel = true; break;
            case VKey::Ok: submit = true; break;
        }
    };
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
        trigger_key(rows[g_swkbd.cursor_row].keys[g_swkbd.cursor_col]);
    }

    const float scale = std::clamp(h / 720.0f, 1.0f, 3.0f);
    const float base_w = numeric ? 390.0f : 680.0f;
    const float win_w = std::min(base_w * scale, std::max(300.0f, w - 36.0f));
    ImGui::SetNextWindowPos({w * 0.5f, h * 0.56f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({win_w, 0.0f}, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(34, 38, 46, 246));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);

    const char* title = numeric ? txt.title_pass : txt.title_text;
    bool open = true;
    ImGui::Begin(title, &open,
                 ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoSavedSettings);
    if (!open) cancel = true;
    if (focus) ImGui::SetWindowFocus();

    if (numeric && min_len > 0 && min_len == max_len) {
        ImGui::Text(txt.hint_digits, min_len);
    } else {
        ImGui::TextUnformatted(txt.hint_text);
    }

    // Input display box.
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float box_h = 38.0f * scale;
    const ImVec2 box_min = ImGui::GetCursorScreenPos();
    const ImVec2 box_max = {box_min.x + avail_w, box_min.y + box_h};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(box_min, box_max, IM_COL32(20, 23, 29, 255), 6.0f * scale);
    dl->AddRect(box_min, box_max, IM_COL32(80, 96, 120, 255), 6.0f * scale, 0, 1.5f * scale);

    const int32_t cur_len = int32_t(std::strlen(g_swkbd.input_buf));
    char disp[560];
    if (numeric && min_len == 3 && max_len == 3) {
        char c0 = cur_len > 0 ? g_swkbd.input_buf[0] : '_';
        char c1 = cur_len > 1 ? g_swkbd.input_buf[1] : '_';
        char c2 = cur_len > 2 ? g_swkbd.input_buf[2] : '_';
        std::snprintf(disp, sizeof(disp), "%c   %c   %c", c0, c1, c2);
    } else {
        const bool blink = (int(ImGui::GetTime() * 2.0) & 1) == 0;
        std::snprintf(disp, sizeof(disp), "%s%s", g_swkbd.input_buf, blink ? "_" : "");
    }
    const ImVec2 tsz = ImGui::CalcTextSize(disp);
    dl->AddText({box_min.x + (avail_w - tsz.x) * 0.5f, box_min.y + (box_h - tsz.y) * 0.5f},
                IM_COL32(240, 246, 255, 255), disp);
    ImGui::Dummy({avail_w, box_h});

    const bool too_short = (min_len > 0 && cur_len > 0 && cur_len < min_len);
    if (too_short) {
        ImGui::TextColored({1.0f, 0.8f, 0.25f, 1.0f}, txt.err_digits, min_len, cur_len, min_len);
    }
    ImGui::Spacing();

    // Virtual key grid.
    const float gap = 5.0f * scale;
    const float key_h = (numeric ? 44.0f : 38.0f) * scale;
    for (int r = 0; r < num_row_count; ++r) {
        const VRow& row = rows[r];
        float total_w = 0.0f;
        for (int c = 0; c < row.count; ++c) total_w += row.keys[c].weight;
        const float usable_w = avail_w - gap * float(row.count - 1);

        for (int c = 0; c < row.count; ++c) {
            if (c > 0) ImGui::SameLine(0.0f, gap);
            const VKey& k = row.keys[c];
            const float kw = usable_w * (k.weight / total_w);
            const bool selected = (r == g_swkbd.cursor_row && c == g_swkbd.cursor_col);

            ImU32 bg = IM_COL32(58, 64, 76, 255);
            if (k.kind == VKey::Ok) bg = IM_COL32(0, 148, 138, 255);
            else if (k.kind == VKey::Cancel) bg = IM_COL32(130, 56, 62, 255);
            else if (k.kind == VKey::Shift && g_swkbd.shift) bg = IM_COL32(48, 118, 175, 255);
            if (selected) bg = (k.kind == VKey::Ok) ? IM_COL32(0, 185, 172, 255) : IM_COL32(78, 90, 112, 255);

            ImGui::PushID(r * 32 + c);
            ImGui::PushStyleColor(ImGuiCol_Button, bg);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(95, 115, 145, 255));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(0, 170, 220, 255));
            if (ImGui::Button(k.label, {kw, key_h})) {
                g_swkbd.cursor_row = r;
                g_swkbd.cursor_col = c;
                trigger_key(k);
            }
            if (ImGui::IsItemHovered() && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
                g_swkbd.cursor_row = r;
                g_swkbd.cursor_col = c;
            }
            if (selected) {
                dl->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                            IM_COL32(0, 215, 255, 255), 4.0f * scale, 0, 2.5f * scale);
            }
            ImGui::PopStyleColor(3);
            ImGui::PopID();
        }
    }

    ImGui::Spacing();
    ImGui::TextDisabled("%s", txt.pad_hint);
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    if (submit && g_swkbd.input_buf[0] == '\0') {
        cancel = true;
        submit = false;
    } else if (submit && too_short) {
        submit = false;
    }

    if (submit) {
        std::lock_guard lk(g_swkbd.mu);
        g_swkbd.result_text = g_swkbd.input_buf;
        g_swkbd.pending_enter = true;
        g_swkbd.pending_cancel = false;
        g_swkbd.active = false;
        overlay::set_screen(nullptr);
    } else if (cancel) {
        std::lock_guard lk(g_swkbd.mu);
        g_swkbd.pending_cancel = true;
        g_swkbd.pending_enter = false;
        g_swkbd.active = false;
        overlay::set_screen(nullptr);
    }
}

void swkbd_noop(CPU& c) { c.x[0] = 0; }
void swkbd_get_image(CPU& c) {
    const uint64_t buf = c.x[1];
    const uint64_t size = c.x[2];
    if (buf && size) {
        const uint64_t n = std::min<uint64_t>(size, 0x100000);
        for (uint64_t off = 0; off + 8 <= n; off += 8) st<uint64_t>(buf + off, 0);
    }
    c.x[0] = 1;
}
void swkbd_work_size(CPU& c) { c.x[0] = 0x1000; }
void swkbd_img_req(CPU& c) {
    if (c.x[1]) st<uint64_t>(c.x[1], 0x1000);
    if (c.x[2]) st<uint64_t>(c.x[2], 0x1000);
    c.x[0] = 0;
}
void swkbd_win_size(CPU& c) {
    if (c.x[1]) st<int32_t>(c.x[1], 0);
    if (c.x[2]) st<int32_t>(c.x[2], 0);
    c.x[0] = 0;
}

void swkbd_init(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.active = false;
    g_swkbd.pending_enter = false;
    g_swkbd.pending_cancel = false;
    g_swkbd.input_buf[0] = '\0';
    c.x[0] = 0;
}

void swkbd_finalize(CPU& c) {
    {
        std::lock_guard lk(g_swkbd.mu);
        g_swkbd.active = false;
        g_swkbd.pending_enter = false;
        g_swkbd.pending_cancel = false;
    }
    overlay::set_screen(nullptr);
    c.x[0] = 0;
}

void swkbd_set_input_text(CPU& c) {
    const uint64_t arg = c.x[1];
    if (arg) {
        const uint64_t str_ptr = ld<uint64_t>(arg);
        const int32_t len = ld<int32_t>(arg + 8);
        std::lock_guard lk(g_swkbd.mu);
        const std::string s = g_swkbd.use_utf8
            ? read_guest_utf8(str_ptr, len > 0 ? size_t(len) : 256)
            : read_guest_utf16(str_ptr, len > 0 ? size_t(len) : 256);
        std::snprintf(g_swkbd.input_buf, sizeof(g_swkbd.input_buf), "%s", s.c_str());
    }
    c.x[0] = 0;
}

void swkbd_set_moved_cb(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.cb_moved = c.x[1];
    c.x[0] = 0;
}
void swkbd_set_enter_cb(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.cb_enter = c.x[1];
    c.x[0] = 0;
}
void swkbd_set_changed_cb(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.cb_changed = c.x[1];
    c.x[0] = 0;
}
void swkbd_set_cancel_cb(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.cb_cancel = c.x[1];
    c.x[0] = 0;
}
void swkbd_set_finished_cb(CPU& c) {
    std::lock_guard lk(g_swkbd.mu);
    g_swkbd.cb_finished = c.x[1];
    c.x[0] = 0;
}

void swkbd_appear(CPU& c) {
    const uint64_t arg = c.x[1];
    if (arg) {
        const uint32_t mode = ld<uint32_t>(arg + 0x000);
        const int32_t cfg_max = ld<int32_t>(arg + 0x020);
        const int32_t cfg_min = ld<int32_t>(arg + 0x024);
        {
            std::lock_guard lk(g_swkbd.mu);
            g_swkbd.keyboard_mode = mode;
            g_swkbd.header.clear();
            g_swkbd.subtext.clear();
            g_swkbd.guide.clear();
            g_swkbd.min_len = (cfg_min > 0 && cfg_min <= 64) ? cfg_min : 0;
            if (mode == 1 && g_swkbd.min_len > 0 && cfg_max == g_swkbd.min_len + 1) {
                g_swkbd.max_len = g_swkbd.min_len;
            } else {
                g_swkbd.max_len = (cfg_max > 0 && cfg_max <= 64) ? cfg_max : 32;
            }
            g_swkbd.password_mode = 0;
            g_swkbd.use_utf8 = false;
            g_swkbd.show_password = false;
            g_swkbd.pending_enter = false;
            g_swkbd.pending_cancel = false;
            g_swkbd.shift = false;
            g_swkbd.cursor_row = 0;
            g_swkbd.cursor_col = 0;
            g_swkbd.focus_next = true;
            g_swkbd.active = true;
        }
        overlay::set_screen(&draw_swkbd_screen);
    }
    c.x[0] = 0;
}

void swkbd_disappear(CPU& c) {
    {
        std::lock_guard lk(g_swkbd.mu);
        g_swkbd.active = false;
    }
    overlay::set_screen(nullptr);
    c.x[0] = 0;
}

void swkbd_calc(CPU& c) {
    bool enter = false, cancel = false, use_utf8 = false;
    std::string text;
    uint64_t cb_enter = 0, cb_changed = 0, cb_cancel = 0, cb_finished = 0;
    {
        std::lock_guard lk(g_swkbd.mu);
        enter = g_swkbd.pending_enter;
        cancel = g_swkbd.pending_cancel;
        if (!enter && !cancel) {
            c.x[0] = 0;
            return;
        }
        g_swkbd.pending_enter = false;
        g_swkbd.pending_cancel = false;
        use_utf8 = g_swkbd.use_utf8;
        text = g_swkbd.result_text;
        cb_enter = g_swkbd.cb_enter;
        cb_changed = g_swkbd.cb_changed;
        cb_cancel = g_swkbd.cb_cancel;
        cb_finished = g_swkbd.cb_finished;
    }

    if (!g_swkbd_guest_buf) g_swkbd_guest_buf = kernel_alloc(0x1000, 0x1000);
    const uint64_t str_addr = g_swkbd_guest_buf;
    const uint64_t enter_arg = g_swkbd_guest_buf + 0x400;
    const uint64_t changed_arg = g_swkbd_guest_buf + 0x800;

    const uint64_t saved_x[4] = {c.x[0], c.x[1], c.x[2], c.x[3]};
    if (enter) {
        int32_t char_len = 0;
        std::memset(reinterpret_cast<void*>(changed_arg), 0, 0x400);
        if (use_utf8) {
            const size_t n = std::min<size_t>(text.size(), 500);
            std::memcpy(reinterpret_cast<void*>(str_addr), text.data(), n);
            st<uint8_t>(str_addr + n, 0);
            std::memcpy(reinterpret_cast<void*>(changed_arg), text.data(), n);
            char_len = int32_t(n);
        } else {
            char_len = write_guest_utf16(str_addr, 501, text);
            write_guest_utf16(changed_arg, 501, text);
        }
        st<uint64_t>(enter_arg + 0x00, str_addr);
        st<int32_t>(enter_arg + 0x08, char_len);
        st<int32_t>(enter_arg + 0x0c, 0);

        // ChangedStringArg: inline char16_t/char buffer[501] at +0x000, stringLength at +0x3ec.
        st<int32_t>(changed_arg + 0x3ec, char_len);
        st<int32_t>(changed_arg + 0x3f0, -1);
        st<int32_t>(changed_arg + 0x3f4, -1);
        st<int32_t>(changed_arg + 0x3f8, char_len);

        if (cb_changed) {
            c.x[0] = changed_arg;
            guest_call(c, cb_changed);
        }
        if (cb_enter) {
            c.x[0] = enter_arg;
            guest_call(c, cb_enter);
        }
    } else if (cancel) {
        if (cb_cancel) guest_call(c, cb_cancel);
        else if (cb_finished) guest_call(c, cb_finished);
    }
    for (int i = 0; i < 4; ++i) c.x[i] = saved_x[i];
    c.x[0] = 0;
}

}  // namespace

NX_HLE("_ZN2nn5swkbd14InlineKeyboardC1Ev", swkbd_noop);
NX_HLE("_ZN2nn5swkbd14InlineKeyboardD1Ev", swkbd_noop);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard10InitializeEPv", swkbd_init);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard8FinalizeEv", swkbd_finalize);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard4CalcEv", swkbd_calc);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard6AppearERKNS0_9AppearArgE", swkbd_appear);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard9DisappearEv", swkbd_disappear);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard8GetImageEPvm", swkbd_get_image);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard25GetImageMemoryRequirementEPmS2_", swkbd_img_req);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard25GetRequiredWorkBufferSizeEv", swkbd_work_size);
NX_HLE("_ZNK2nn5swkbd14InlineKeyboard13GetWindowSizeEPiS2_", swkbd_win_size);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard12SetCursorPosEi", swkbd_noop);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard12SetInputTextERKNS0_9InputTextE", swkbd_set_input_text);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard22SetMovedCursorCallbackEPFvPKNS0_14MovedCursorArgEE", swkbd_set_moved_cb);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard23SetDecidedEnterCallbackEPFvPKNS0_15DecidedEnterArgEE", swkbd_set_enter_cb);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard24SetChangedStringCallbackEPFvPKNS0_16ChangedStringArgEE", swkbd_set_changed_cb);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard24SetDecidedCancelCallbackEPFvvE", swkbd_set_cancel_cb);
NX_HLE("_ZN2nn5swkbd14InlineKeyboard27SetFinishedKeyboardCallbackEPFvvE", swkbd_set_finished_cb);

}  // namespace nx

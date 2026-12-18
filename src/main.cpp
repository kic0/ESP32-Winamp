#include <Arduino.h>
#include <SD.h>
#include <SPI.h>
#include <BluetoothA2DPSource.h>
#include <MP3DecoderHelix.h>
#include <TFT_eSPI.h>
#include "pins.h"
#include "cyd_touch.h"
#include "icons.h"
#include "winamp_skin.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include <esp_avrc_api.h>
#include <esp_bt_defs.h>
#include <esp_task_wdt.h>
#include <vector>
#include <algorithm>
#include <cctype>

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled! Please run `make menuconfig` to enable it
#endif

// =========================================================================
// Winamp Theme Color Palette (16-bit RGB565)
// =========================================================================
#define WA_BG          0x0821   // Very dark charcoal background
#define WA_TEXT_GREEN  0x07E0   // Classic Winamp neon green (TFT_GREEN)
#define WA_TEXT_CYAN   0x07FF   // Cyan for secondary info
#define WA_TEXT_ORANGE 0xFDA0   // Amber / Orange
#define WA_TEXT_WHITE  0xFFFF   // White
#define WA_SELECT_BLUE 0x001B   // Classic Winamp Playlist selection royal blue
#define WA_SELECT_LINE 0x07E0   // Neon green border around selected item
#define WA_LED_DIM     0x0180   // Dim unlit 7-segment LED segments

// Dynamic visualizer and player timing state
uint8_t spectrum_levels[16] = {0};
uint8_t peak_levels[16] = {0};
uint8_t peak_decay[16] = {0};
uint8_t last_drawn_spectrum[16] = {0};
unsigned long song_start_millis = 0;
uint32_t song_elapsed_seconds = 0;
uint32_t last_drawn_elapsed_seconds = 0xFFFFFFFF;
bool last_drawn_playing_state = false;
int last_drawn_seeker_x = -1;

// =========================================================================
// Configuration & Hardware
// =========================================================================
#define SCREEN_WIDTH  320
#define SCREEN_HEIGHT 240

// Backlight & Onboard RGB Charging LED PWM configuration (5kHz, 8-bit resolution)
#define LCD_BL_PWM_CHANNEL    0
#define LED_RED_PWM_CHANNEL   1
#define LED_GREEN_PWM_CHANNEL 2
#define LCD_BL_PWM_FREQ       5000
#define LCD_BL_PWM_RES        8

#define BRIGHTNESS_FULL     192  // 75% duty cycle (192 / 255)
#define BRIGHTNESS_DIM      102  // 40% duty cycle (102 / 255 - power-saving)
#define BRIGHTNESS_OFF      0    // Completely off

const unsigned long SCREEN_DIM_TIMEOUT = 30000;   // 30 seconds dim timer
const unsigned long SCREEN_OFF_TIMEOUT = 60000;   // 60 seconds sleep timer
unsigned long last_activity_time = 0;
unsigned long touch_ignore_until = 0;
bool is_display_on = true;
bool is_display_dimmed = false;
bool is_pocket_mode = false;
bool is_charging_mode = false;
volatile bool charging_mode_cooldown_req = false;
bool ui_dirty = true;

inline void set_backlight_brightness(uint8_t brightness) {
    ledcWrite(LCD_BL_PWM_CHANNEL, brightness);
}

// Active-LOW onboard RGB LED helper (0 = OFF, 255 = full brightness)
inline void set_charging_led(uint8_t r, uint8_t g) {
    static uint8_t last_r = 255;
    static uint8_t last_g = 255;
    if (r != last_r) {
        ledcWrite(LED_RED_PWM_CHANNEL, 255 - r);
        last_r = r;
    }
    if (g != last_g) {
        ledcWrite(LED_GREEN_PWM_CHANNEL, 255 - g);
        last_g = g;
    }
}

TFT_eSPI tft = TFT_eSPI();
CYD_Touch touch;

void sleep_display() {
    if (is_display_on) {
        is_display_on = false;
        is_display_dimmed = false;
        set_backlight_brightness(BRIGHTNESS_OFF);
        tft.writecommand(0x10); // ILI9341 Sleep In (shuts down display driver oscillator & panel scan)
        touch_ignore_until = millis() + 500;
        Serial.println("[Display] Display IC & Backlight turned off (playback continues uninterrupted)");
    }
}

void wake_display() {
    if (is_pocket_mode) return; // Keep display OFF while Pocket Mode is active
    if (!is_display_on) {
        tft.writecommand(0x11); // ILI9341 Sleep Out (wake display driver IC)
        delay(120);            // 120ms stabilization delay required by ILI9341 before backlight / rendering
        is_display_on = true;
        is_display_dimmed = false;
        last_activity_time = millis();
        set_backlight_brightness(BRIGHTNESS_FULL);
        ui_dirty = true;
        touch_ignore_until = millis() + 600; // 600ms grace period so wake tap never triggers buttons
        Serial.println("[Display] Display IC & Backlight woken up to full 75% brightness");
    } else if (is_display_dimmed) {
        is_display_dimmed = false;
        last_activity_time = millis();
        set_backlight_brightness(BRIGHTNESS_FULL);
        touch_ignore_until = millis() + 500;
        Serial.println("[Display] Backlight restored to full 75% brightness from dimmed state");
    }
}

// =========================================================================
// State Definitions
// =========================================================================
enum Button {
    UP,
    DOWN,
    SELECT,
    STOP,
    PREV_TRACK,
    NEXT_TRACK,
    PLAY_CMD,
    PAUSE_CMD,
    TOGGLE_PLAY,
    TOGGLE_SHUFFLE
};

enum AppState {
    STARTUP,
    BT_DISCOVERY,
    BT_CONNECTING,
    ARTIST_SELECTION,
    PLAYLIST_SELECTION,
    PLAYER
};

AppState currentState = STARTUP;

// =========================================================================
// Bluetooth Discovery & Connection
// =========================================================================
struct DiscoveredBTDevice {
    String name;
    esp_bd_addr_t address;
    bool is_saved = false;
    bool is_detected = false;
    unsigned long last_seen = 0;
    unsigned long first_detected_ms = 0;
};
struct SavedBTDevice {
    String name;
    esp_bd_addr_t address;
    unsigned long last_seen = 0;
};
std::vector<SavedBTDevice> saved_bt_devices;
std::vector<DiscoveredBTDevice> bt_devices;
int selected_bt_device = 0;
int bt_discovery_scroll_offset = 0;
volatile bool is_scanning = false;
volatile bool is_bt_connected = false;
volatile bool is_connecting = false;
volatile bool pending_connect = false;
volatile bool pending_bt_disconnect = false;
volatile esp_a2d_audio_state_t current_audio_stream_state = ESP_A2D_AUDIO_STATE_STOPPED;
unsigned long last_a2dp_start_req_ms = 0;
unsigned long last_bt_scan_time = 0;
unsigned long bt_connected_timestamp = 0;
String pending_connect_name = "";
unsigned long connection_start_time = 0;
esp_bd_addr_t target_bt_address;
bool delete_confirm_pending = false;
unsigned long delete_confirm_until = 0;
int delete_confirm_target_index = -1;

// =========================================================================
// Library & Playlist Navigation with Natural Sorting
// =========================================================================
enum FileType { MP3, WAV };
struct Song {
    String path;
    FileType type;
};

// =========================================================================
// UTF-8 Transliteration & Sanitization for Display
// Converts accented multi-byte UTF-8 sequences to clean, legible ASCII
// so built-in CP437 fonts render correctly without distortion or clipping.
// =========================================================================
String sanitize_utf8_to_ascii(const String& input) {
    String out = "";
    out.reserve(input.length());
    size_t len = input.length();
    size_t i = 0;

    while (i < len) {
        unsigned char c = (unsigned char)input[i];

        if (c < 0x80) {
            if (c >= 32 && c <= 126) {
                out += (char)c;
            }
            i++;
        } else if ((c & 0xE0) == 0xC0) {
            // 2-byte UTF-8 sequence (0xC0..0xDF)
            if (i + 1 < len) {
                unsigned char c2 = (unsigned char)input[i + 1];
                uint16_t codepoint = ((c & 0x1F) << 6) | (c2 & 0x3F);

                switch (codepoint) {
                    // Latin-1 Uppercase Accents -> A, C, E, I, D, N, O, U, Y, ss
                    case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3: case 0x00C4: case 0x00C5:
                        out += 'A'; break;
                    case 0x00C6: out += "AE"; break;
                    case 0x00C7: out += 'C'; break;
                    case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB:
                        out += 'E'; break;
                    case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF:
                        out += 'I'; break;
                    case 0x00D0: out += 'D'; break;
                    case 0x00D1: out += 'N'; break;
                    case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5: case 0x00D6: case 0x00D8:
                        out += 'O'; break;
                    case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC:
                        out += 'U'; break;
                    case 0x00DD: out += 'Y'; break;
                    case 0x00DF: out += "ss"; break;

                    // Latin-1 Lowercase Accents -> a, c, e, i, d, n, o, u, y
                    case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3: case 0x00E4: case 0x00E5:
                        out += 'a'; break;
                    case 0x00E6: out += "ae"; break;
                    case 0x00E7: out += 'c'; break;
                    case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB:
                        out += 'e'; break;
                    case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF:
                        out += 'i'; break;
                    case 0x00F0: out += 'd'; break;
                    case 0x00F1: out += 'n'; break;
                    case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5: case 0x00F6: case 0x00F8:
                        out += 'o'; break;
                    case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC:
                        out += 'u'; break;
                    case 0x00FD: case 0x00FF: out += 'y'; break;

                    // Latin Extended A (Central European)
                    case 0x0104: case 0x0105: out += (codepoint == 0x0104 ? 'A' : 'a'); break;
                    case 0x0106: case 0x0107: out += (codepoint == 0x0106 ? 'C' : 'c'); break;
                    case 0x0118: case 0x0119: out += (codepoint == 0x0118 ? 'E' : 'e'); break;
                    case 0x0141: case 0x0142: out += (codepoint == 0x0141 ? 'L' : 'l'); break;
                    case 0x0143: case 0x0144: out += (codepoint == 0x0143 ? 'N' : 'n'); break;
                    case 0x015A: case 0x015B: out += (codepoint == 0x015A ? 'S' : 's'); break;
                    case 0x0179: case 0x017A: case 0x017B: case 0x017C:
                        out += (codepoint == 0x0179 || codepoint == 0x017B ? 'Z' : 'z'); break;

                    // Common Symbols
                    case 0x00A0: out += ' '; break; // non-breaking space
                    case 0x00AB: case 0x00BB: out += '"'; break;
                    case 0x00A9: out += "(c)"; break;
                    case 0x00AE: out += "(r)"; break;
                    default: break;
                }
                i += 2;
            } else {
                i++;
            }
        } else if ((c & 0xF0) == 0xE0) {
            // 3-byte UTF-8 sequence (0xE0..0xEF)
            if (i + 2 < len) {
                unsigned char c2 = (unsigned char)input[i + 1];
                unsigned char c3 = (unsigned char)input[i + 2];
                uint16_t codepoint = ((c & 0x0F) << 12) | ((c2 & 0x3F) << 6) | (c3 & 0x3F);

                switch (codepoint) {
                    case 0x2013: case 0x2014: out += '-'; break; // en-dash, em-dash
                    case 0x2018: case 0x2019: out += '\''; break; // single quotes
                    case 0x201C: case 0x201D: out += '"'; break; // double quotes
                    case 0x2026: out += "..."; break; // ellipsis
                    default: break;
                }
                i += 3;
            } else {
                i++;
            }
        } else if ((c & 0xF8) == 0xF0) {
            // 4-byte UTF-8 sequence - skip
            i += (i + 3 < len) ? 4 : 1;
        } else {
            // Skip continuation byte or invalid byte
            i++;
        }
    }
    return out;
}

// Natural comparison function for natural order sorting (e.g., 1, 2, ..., 10, 11)
// Fully safe for UTF-8 and extended characters with strict weak ordering
bool naturalCompare(const String& a, const String& b) {
    size_t i = 0, j = 0;
    size_t a_len = a.length();
    size_t b_len = b.length();

    while (i < a_len && j < b_len) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[j];

        if (isdigit(ca) && isdigit(cb)) {
            size_t i_start = i;
            while (i < a_len && isdigit((unsigned char)a[i])) i++;
            size_t j_start = j;
            while (j < b_len && isdigit((unsigned char)b[j])) j++;

            size_t i_num_start = i_start;
            while (i_num_start < i && a[i_num_start] == '0') i_num_start++;
            size_t j_num_start = j_start;
            while (j_num_start < j && b[j_num_start] == '0') j_num_start++;

            size_t i_digits = i - i_num_start;
            size_t j_digits = j - j_num_start;

            if (i_digits != j_digits) {
                return i_digits < j_digits;
            }

            for (size_t p = 0; p < i_digits; ++p) {
                unsigned char da = (unsigned char)a[i_num_start + p];
                unsigned char db = (unsigned char)b[j_num_start + p];
                if (da != db) {
                    return da < db;
                }
            }

            size_t i_zeros = i_num_start - i_start;
            size_t j_zeros = j_num_start - j_start;
            if (i_zeros != j_zeros) {
                return i_zeros < j_zeros;
            }
        } else {
            unsigned char la = tolower(ca);
            unsigned char lb = tolower(cb);
            if (la != lb) {
                return la < lb;
            }
            i++;
            j++;
        }
    }
    return (i >= a_len && j < b_len);
}

std::vector<String> artists;
int selected_artist = 0;
int artist_scroll_offset = 0;

std::vector<String> playlists;
int selected_playlist = 0;
int playlist_scroll_offset = 0;
String loaded_playlists_artist = "";

// Compact in-RAM Artists + Albums index (single flat char pool, ~1.5-2.5KB total, zero fragmentation)
struct ArtistAlbumIndex {
    std::vector<char> pool;              // Null-terminated album names packed back-to-back
    std::vector<uint32_t> album_offsets; // Byte offset into `pool` for each album
    std::vector<uint16_t> artist_start;  // Start index in `album_offsets` per artist (matches artists[i+1])
    std::vector<uint16_t> artist_count;  // Album count per artist
    bool preloaded = false;
};
ArtistAlbumIndex library_index;

// =========================================================================
// SD Card Root Directories & Favourites File-Offset Index
// =========================================================================
const char* DATA_ROOT_DIR = "/data";
const char* MUSIC_ROOT_DIR = "/mp3";
const char* FAVOURITES_FILE = "/data/favourites.txt";
const char* FAVOURITES_ARTIST_LABEL = "Favourites";

bool current_song_is_favourite = false;
std::vector<uint32_t> cached_fav_hashes;  // 4-byte FNV-1a case-insensitive path hashes
std::vector<uint32_t> cached_fav_offsets; // 4-byte line start offsets in /data/favourites.txt

constexpr int FAV_WINDOW_SIZE = 5;
struct FavRowCache {
    Song window[FAV_WINDOW_SIZE];
    int window_start = -1;
    int window_count = 0;

    Song active_slot;
    int active_idx = -1;

    Song viewed_slot;
    int viewed_idx = -1;

    Song empty_slot = {"", MP3};

    void invalidate() {
        window_start = -1;
        window_count = 0;
        active_idx = -1;
        viewed_idx = -1;
    }
};
FavRowCache fav_cache;

const Song& get_favourite_song(int idx, bool is_active_role);
void fav_cache_preload_window(int start_idx);

// Hybrid playlist container:
// - Normal albums (5-20 tracks): keeps tracks directly in RAM (ram_songs).
// - Favourites (scales to 1,000+ tracks): stores ZERO path strings permanently; reads on demand
//   through cached_fav_offsets[] + FavRowCache (5 visible rows + pinned active track = 0 SD reads
//   during steady playback and UI redraws).
class PlaylistStore {
private:
    std::vector<Song> ram_songs;
    bool fav_backed = false;
    bool is_active_role = false;

public:
    explicit PlaylistStore(bool active_role = false) : is_active_role(active_role) {}

    PlaylistStore& operator=(const PlaylistStore& other) {
        if (this != &other) {
            fav_backed = other.fav_backed;
            if (fav_backed) {
                ram_songs.clear();
                ram_songs.shrink_to_fit();
            } else {
                ram_songs = other.ram_songs;
            }
        }
        return *this;
    }

    bool is_fav_backed() const { return fav_backed; }

    void use_favourites() {
        fav_backed = true;
        ram_songs.clear();
        ram_songs.shrink_to_fit();
    }

    size_t size() const {
        return fav_backed ? cached_fav_offsets.size() : ram_songs.size();
    }

    bool empty() const {
        return size() == 0;
    }

    void clear() {
        fav_backed = false;
        ram_songs.clear();
    }

    void shrink_to_fit() {
        ram_songs.shrink_to_fit();
    }

    void reserve(size_t n) {
        if (!fav_backed) ram_songs.reserve(n);
    }

    void push_back(const Song& s) {
        fav_backed = false;
        ram_songs.push_back(s);
    }

    std::vector<Song>::iterator begin() { return ram_songs.begin(); }
    std::vector<Song>::iterator end()   { return ram_songs.end(); }

    const Song& operator[](size_t idx) const {
        if (fav_backed) {
            return get_favourite_song((int)idx, is_active_role);
        }
        return ram_songs[idx];
    }
};

// =========================================================================
// Active Playback State (Currently streaming audio source)
// =========================================================================
PlaylistStore active_playlist_files(true);
String active_playlist_path = "";
int active_song_index = 0;

// =========================================================================
// Viewed Playlist State (Player screen list view)
// =========================================================================
PlaylistStore current_playlist_files(false);
String viewed_playlist_path = "";
String viewed_artist_name = "";
String viewed_album_name = "";
int selected_song_in_player = 0;
int player_scroll_offset = 0;

inline bool is_viewing_active_playlist() {
    return (!active_playlist_files.empty() && 
            active_playlist_path.length() > 0 && 
            active_playlist_path == viewed_playlist_path);
}

bool is_playing = false;
bool song_started = false;
bool playback_stopped_by_user = false;
int paused_song_index = -1;
unsigned long paused_song_position = 0;

// =========================================================================
// Shuffle Mode Globals
// =========================================================================
bool is_shuffle_enabled = false;
std::vector<int> shuffle_order;
int shuffle_pos = 0;

void init_shuffle_order(int current_idx = -1);
void sync_shuffle_position(int track_idx);
void draw_player_shuffle_button();

// =========================================================================
// Scrolling Text Marquee
// =========================================================================
const int MAX_MARQUEE_LINES = 10;
bool is_marquee_active[MAX_MARQUEE_LINES] = {false};
unsigned long marquee_start_time[MAX_MARQUEE_LINES] = {0};
String marquee_text[MAX_MARQUEE_LINES];

// =========================================================================
// Audio & Decoder Globals
// =========================================================================
volatile int diag_sample_rate = 0;
volatile int diag_bits_per_sample = 0;
volatile int diag_channels = 0;
volatile int diag_bitrate = 128000;
int current_volume = 39; // Default boot volume: 30% (39/127)
volatile int pending_remote_volume = -1;
volatile int pending_volume_step = 0;
volatile int pending_remote_transport = -1;
volatile bool peer_supports_abs_volume = false;
unsigned long pending_avrc_vol_sync_ms = 0;
unsigned long bt_avrc_sync_until_ms = 0;
unsigned long last_local_vol_change_ms = 0;
bool is_vol_overlay_open = false;
unsigned long vol_overlay_last_interaction = 0;
String connected_bt_name = "";

extern "C" void ccall_a2d_app_heart_beat(TIMER_ARG_TYPE arg);
extern "C" int32_t ccall_bt_app_a2d_data_cb(uint8_t *data, int32_t len);
void esp_bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

class AppA2DPSource : public BluetoothA2DPSource {
public:
    // Override set_volume so AVRCP responses/notifications NEVER echo SET_ABSOLUTE_VOLUME back to peer
    void set_volume(uint8_t volume) override {
        volume_value = std::min((int)volume, 0x7F);
        is_volume_used = true;
        volume_control()->set_volume(volume_value);
        volume_control()->set_enabled(true);
    }

    // Cleanly start/resume A2DP media stream without colliding CHECK_SRC_RDY + START commands
    void ensure_media_started() {
        if (s_a2d_state != APP_AV_STATE_CONNECTED) {
            s_a2d_state = APP_AV_STATE_CONNECTED;
        }
        if (s_media_state == 0) { // APP_AV_MEDIA_STATE_IDLE: let ACK handler issue START and advance s_media_state
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (s_media_state != 3) { // Avoid interfering with APP_AV_MEDIA_STATE_STOPPING (disconnect)
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
        }
    }

    // Cleanly suspend A2DP media stream on pause/stop without tearing down the BT connection
    void suspend_media_stream() {
        if (s_media_state != 3) { // Never interfere with APP_AV_MEDIA_STATE_STOPPING (disconnect)
            // Keep s_media_state at STARTED (2) so the 10s heartbeat does not auto-restart while paused
            s_media_state = 2;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND);
        }
    }

protected:
    // Override stack-up handler to eliminate ESP32-A2DP's hardcoded 10s blocking delay,
    // disable unsolicited discoverability/advertising, and prevent rogue internal discovery scans.
    void av_hdl_stack_evt(uint16_t event, void *p_param) override {
        if (event == 0) { // BT_APP_EVT_STACK_UP
            esp_bt_gap_set_device_name(dev_name);
            esp_bt_gap_register_callback(ccall_app_gap_callback);

            esp_avrc_ct_init();
            esp_avrc_ct_register_callback(ccall_app_rc_ct_callback);

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(4, 0, 0)
            if (is_passthru_active) {
                esp_avrc_tg_init();
                esp_avrc_tg_register_callback(ccall_app_rc_tg_callback);
            }
            esp_avrc_rn_evt_cap_mask_t evt_set = {0};
            for (auto evt : avrc_rn_events) {
                esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, evt);
            }
            esp_avrc_tg_set_rn_evt_cap(&evt_set);
#endif

            esp_a2d_source_init();
            esp_a2d_register_callback(&ccall_app_a2d_callback);
            esp_a2d_source_register_data_callback(&ccall_bt_app_a2d_data_cb);

            // Source-only player: stay non-connectable & non-discoverable (no advertising)
            esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
            s_a2d_state = APP_AV_STATE_UNCONNECTED;
            s_media_state = 0;

            s_tmr = xTimerCreate("connTmr", (10000 / portTICK_PERIOD_MS), pdTRUE,
                                 nullptr, ccall_a2d_app_heart_beat);
            xTimerStart(s_tmr, portMAX_DELAY);
            Serial.println("[BT] Stack UP (source-only, non-discoverable, instant ready)");
        }
    }

    // Route discovery/name events to our UI handler while preserving PIN/SSP pairing & ACL disconnect events
    void app_gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) override {
        switch (event) {
            case ESP_BT_GAP_DISC_RES_EVT:
            case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
            case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
                esp_bt_gap_cb(event, param);
                break;
            case ESP_BT_GAP_AUTH_CMPL_EVT:
                if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
                    Serial.printf("[BT] Auth success: %s\n", (char*)param->auth_cmpl.device_name);
                } else {
                    Serial.printf("[BT] Auth failed, status=%d\n", param->auth_cmpl.stat);
                }
                break;
            case ESP_BT_GAP_PIN_REQ_EVT:
                Serial.println("[BT] PIN request -> replying with default PIN");
                esp_bt_gap_pin_reply(param->pin_req.bda, true, pin_code_len, pin_code);
                break;
            case ESP_BT_GAP_CFM_REQ_EVT:
                Serial.println("[BT] SSP confirm request -> accepting");
                esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
                break;
#if ESP_IDF_VERSION > ESP_IDF_VERSION_VAL(4, 4, 4)
            case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
                Serial.println("[BT] ACL link dropped");
                if (connection_state != ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                    connection_state = ESP_A2D_CONNECTION_STATE_DISCONNECTED;
                    s_a2d_state = APP_AV_STATE_UNCONNECTED;
                    s_media_state = 0;
                    if (connection_state_callback != nullptr) {
                        connection_state_callback(connection_state, connection_state_obj);
                    }
                }
                break;
#endif
            default:
                break;
        }
    }

    // Keep ESP32-A2DP's internal s_a2d_state strictly in sync with Bluedroid connection events
    void bt_app_av_sm_hdlr(uint16_t event, void *param) override {
        if (event == ESP_A2D_CONNECTION_STATE_EVT && param != nullptr) {
            esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;
            if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
                s_a2d_state = APP_AV_STATE_CONNECTED;
                s_media_state = 0;
            } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTING) {
                s_a2d_state = APP_AV_STATE_CONNECTING;
            } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
                s_a2d_state = APP_AV_STATE_UNCONNECTED;
                s_media_state = 0;
            }
        }
        BluetoothA2DPSource::bt_app_av_sm_hdlr(event, param);
    }

    // Override AVRCP notification handler per AVRCP 1.6 spec: accept peer volume without echoing SET_ABSOLUTE_VOLUME
    void bt_av_notify_evt_handler(uint8_t event_id, esp_avrc_rn_param_t *event_parameter) override {
        if (event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            uint8_t new_volume = std::min((int)event_parameter->volume, 0x7F);
            set_volume(new_volume);
            bt_av_volume_changed(); // Re-register for next peer volume change
        }
    }
};
AppA2DPSource a2dp;
class AppLinearVolumeControl : public A2DPLinearVolumeControl {
public:
    AppLinearVolumeControl() {
        volumeFactorMax = 128;
        volumeFactor = 39;
        is_volume_used = true;
    }
    void set_volume(uint8_t volume) override {
        // Called by ESP32-A2DP on AVRCP absolute volume response / peer volume change.
        // Confirm peer handles hardware gain itself so we avoid double-attenuation!
        int clamped = std::min((int)volume, 127);
        peer_supports_abs_volume = true;
        volumeFactor = (clamped == 0) ? 0 : 128;
        is_volume_used = true;
        pending_remote_volume = clamped;
    }
    void set_volume_factor(uint8_t volume) {
        int clamped = std::min((int)volume, 127);
        if (peer_supports_abs_volume) {
            // Peer BT hardware amp scales loudness: keep PCM at unity (128/128) or digital mute (0)
            volumeFactor = (clamped == 0) ? 0 : 128;
        } else {
            // Non-AVRCP peer: software PCM scaling with exact unity gain (128/128) at 100% (127)
            volumeFactor = (clamped >= 127) ? 128 : clamped;
        }
        is_volume_used = true;
    }
};
AppLinearVolumeControl linear_volume;

inline void send_bt_absolute_volume(int vol) {
    if (!is_bt_connected) return;
    static uint8_t avrc_tl = 5;
    avrc_tl = (avrc_tl >= 15) ? 5 : (avrc_tl + 1); // Labels 5..15 (avoid ESP32-A2DP reserved 0..4)
    esp_avrc_ct_send_set_absolute_volume_cmd(avrc_tl, (uint8_t)constrain(vol, 0, 127));
}

inline void apply_volume(int vol, bool notify_bt = true) {
    current_volume = constrain(vol, 0, 127);
    linear_volume.set_volume_factor(current_volume);
    if (notify_bt && is_bt_connected) {
        last_local_vol_change_ms = millis();
        send_bt_absolute_volume(current_volume);
    }
}
class PersistentMP3Decoder : public libhelix::MP3DecoderHelix {
public:
    void resetForNextSong() {
        frame_buffer.reset();
        frame_counter = 0;
        parse_0_count = 0;
        memset(&mp3FrameInfo, 0, sizeof(MP3FrameInfo));
    }

    bool begin() override {
        if (!active) {
            // First time initialization (done in setup() at boot)
            return MP3DecoderHelix::begin();
        }
        // If already active, keep all allocated buffers intact to avoid heap fragmentation!
        resetForNextSong();
        return true;
    }

    void end() override {
        // Keep HMP3Decoder and internal buffers permanently allocated in RAM
        resetForNextSong();
    }
};

PersistentMP3Decoder decoder;
File audioFile;
volatile uint32_t current_file_size = 0;
volatile uint32_t current_file_position = 0;
volatile bool song_finished = false;
#define PCM_BUF_SIZE 4096
#define PCM_BUF_MASK (PCM_BUF_SIZE - 1)
#define MP3_FEED_SLICE 128
uint8_t read_buffer[1024];
int read_buf_pos = 0;
int read_buf_len = 0;
int16_t pcm_buffer[PCM_BUF_SIZE]; // Zero-copy ring buffer (~46ms stereo PCM at 44.1kHz)
int32_t pcm_read_pos = 0;
int32_t pcm_write_pos = 0;
int32_t pcm_buffer_len = 0;

// Lightweight fixed-point (16.16) linear resampler state for non-44.1kHz MP3s (e.g. 48kHz, 32kHz, 22.05kHz)
uint32_t resamp_phase = 0;
int16_t resamp_prev_l = 0;
int16_t resamp_prev_r = 0;
bool resamp_has_prev = false;

inline void reset_pcm_buffer() {
    pcm_read_pos = 0;
    pcm_write_pos = 0;
    pcm_buffer_len = 0;
    read_buf_pos = 0;
    read_buf_len = 0;
    resamp_phase = 0;
    resamp_prev_l = 0;
    resamp_prev_r = 0;
    resamp_has_prev = false;
}

SemaphoreHandle_t audio_mutex = NULL;
volatile bool is_decoder_active = false;
volatile bool sd_browsing_active = false;

// Forward Declarations
int32_t get_data_frames(Frame *frame, int32_t frame_count);
int32_t get_wav_data_frames(Frame *frame, int32_t frame_count);
void pcm_data_callback(MP3FrameInfo &info, short *pcm_buffer_cb, size_t len, void *ref);
void bt_connection_state_cb(esp_a2d_connection_state_t state, void* ptr);
void bt_audio_state_cb(esp_a2d_audio_state_t state, void* ptr);
void bt_avrc_passthru_cb(uint8_t key, bool isReleased);
void esp_bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
void get_bt_device_props(esp_bt_gap_cb_param_t *param);
bool load_saved_bt_devices();
void save_saved_bt_devices();
void add_or_update_saved_device(const esp_bd_addr_t addr, const String &name);
void handle_bt_delete_button();
void reset_bt_discovery_list();
bool attempt_auto_connect();
void start_bt_connection(const esp_bd_addr_t addr, const String &name);
void update_bt_discovery();
void trigger_bt_discovery();
void handle_bt_disconnect();
void preload_music_library();
void scan_artists();
void scan_playlists(String artist_name);
void scan_songs(String full_path);
void handle_button_press(Button button);
void stop_playback();
void play_file(String filename, unsigned long seek_position = 0);
void play_wav(String filename, unsigned long seek_position = 0);
void play_mp3(String filename, unsigned long seek_position = 0);
void play_song(Song song, unsigned long seek_position = 0);
void handle_audio_playback();
void process_touch(int tx, int ty);
void load_favourites_cache(bool force_reload = false);
bool is_song_in_favourites(const String& song_path);
bool toggle_song_favourite(const String& song_path);
void draw_player_fav_button(bool is_fav);
void load_and_play_favourites();
String get_current_artist_name();
void ensure_favourites_in_artists();
int get_active_player_song_index();
void restore_bg_region(int rx, int ry, int rw, int rh);
void draw_battery_indicator(bool clear_bg = false, bool anim_only = false);
void draw_charging_mode_ui(bool full_redraw = false, bool anim_only = false);
void enter_charging_mode();
bool display_bmp_image(const char* filepath, int y_override = -1);
void update_battery_reading(bool force_immediate = false);
void draw_winamp_footer(bool clear_bg = false, bool vol_only = false);
void draw_volume_indicator(bool clear_bg = false);
void open_vol_overlay();
void close_vol_overlay();
void draw_vol_overlay(bool slider_only = false);
void set_volume_from_touch_x(int tx);
void handle_vol_overlay_touch(int tx, int ty);

// =========================================================================
// WAV File Support
// =========================================================================
struct WavHeader {
    uint16_t audio_format = 1;
    uint16_t num_channels = 2;
    uint32_t sample_rate = 44100;
    uint16_t bit_depth = 16;
    uint32_t data_offset = 44;
    uint32_t data_size = 0;
};

bool parse_wav_header(String path, WavHeader &header) {
    File file = SD.open(path);
    if (!file) {
        Serial.printf("Failed to open WAV file: %s\n", path.c_str());
        return false;
    }
    char riff[12];
    if (file.readBytes(riff, 12) != 12) {
        file.close();
        return false;
    }
    if (memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0) {
        Serial.println("Invalid WAV file format (not RIFF/WAVE)");
        file.close();
        return false;
    }

    bool found_fmt = false;
    bool found_data = false;

    while (file.available() >= 8) {
        char chunk_id[4];
        uint32_t chunk_size = 0;
        if (file.readBytes(chunk_id, 4) != 4) break;
        if (file.readBytes((char*)&chunk_size, 4) != 4) break;

        if (memcmp(chunk_id, "fmt ", 4) == 0) {
            uint16_t format = 0;
            file.readBytes((char*)&format, 2);
            file.readBytes((char*)&header.num_channels, 2);
            file.readBytes((char*)&header.sample_rate, 4);
            file.seek(file.position() + 6); // skip byte_rate (4) and alignment (2)
            file.readBytes((char*)&header.bit_depth, 2);
            header.audio_format = format;
            found_fmt = true;
            uint32_t rem = (chunk_size > 16) ? (chunk_size - 16) : 0;
            rem += (chunk_size & 1); // RIFF chunks are 2-byte aligned
            if (rem > 0) {
                file.seek(file.position() + rem);
            }
        } else if (memcmp(chunk_id, "data", 4) == 0) {
            header.data_offset = file.position();
            header.data_size = chunk_size;
            found_data = true;
            break;
        } else {
            file.seek(file.position() + chunk_size + (chunk_size & 1));
        }
    }
    file.close();
    return found_fmt && found_data;
}

// =========================================================================
// A2DP Audio Stream Callbacks
// =========================================================================
int32_t get_wav_data_frames(Frame *frame, int32_t frame_count) {
    int32_t result = 0;
    if (xSemaphoreTake(audio_mutex, 25 / portTICK_PERIOD_MS) == pdTRUE) {
        if (audioFile && audioFile.available()) {
            int bytes_per_sample = (diag_bits_per_sample > 0) ? (diag_bits_per_sample / 8) : 2;
            if (bytes_per_sample > 2) bytes_per_sample = 2; // Prevent frame[] buffer overflow on 24/32-bit files
            int channels = (diag_channels == 1) ? 1 : 2;
            int bytes_per_frame = channels * bytes_per_sample;
            if (bytes_per_frame <= 0) bytes_per_frame = 4;
            int bytes_to_read = frame_count * bytes_per_frame;
            int bytes_read = audioFile.read((uint8_t*)frame, bytes_to_read);
            if (bytes_read > 0) {
                result = bytes_read / bytes_per_frame;
            }
            current_file_position = audioFile.position();

            if (channels == 1 && result > 0) {
                // If mono, expand in-place backwards
                int16_t *src = (int16_t*)frame;
                for (int i = result - 1; i >= 0; i--) {
                    int16_t s = src[i];
                    frame[i].channel1 = s;
                    frame[i].channel2 = s;
                }
            }

            // Real-time 16-band audio visualizer spectrum computation directly from WAV stream
            if (is_playing && result >= 32) {
                int step = result / 16;
                for (int b = 0; b < 16; b++) {
                    int32_t sum = 0;
                    int count = (step > 16) ? 16 : step;
                    for (int k = 0; k < count; k++) {
                        sum += abs(frame[b * step + k].channel1);
                    }
                    int avg = sum / count;
                    int target = map(constrain(avg, 100, 14000), 100, 14000, 1, 16);
                    spectrum_levels[b] = (spectrum_levels[b] + target) / 2;
                }
            }
        } else if (audioFile && !audioFile.available()) {
            song_finished = true;
        }
        xSemaphoreGive(audio_mutex);
    }

    return result;
}

int32_t get_data_frames(Frame *frame, int32_t frame_count) {
    // Try to acquire audio_mutex to refill pcm_buffer from SD.
    // If loopTask is briefly reading a directory on SD (sd_browsing_active),
    // skip the SD refill for this single tick and keep streaming seamlessly from pcm_buffer!
    bool got_mutex = (xSemaphoreTake(audio_mutex, 2 / portTICK_PERIOD_MS) == pdTRUE);

    if (got_mutex) {
        if (!is_decoder_active || !audioFile) {
            xSemaphoreGive(audio_mutex);
            return 0;
        }

        // Keep PCM ring buffer topped up using 128-byte feed slices so at most ONE MP3 frame
        // is decoded per write() call (prevents pcm_buffer overflow on 128kbps / 192kbps / VBR files!)
        int max_frame_samples = (diag_sample_rate == 32000 || diag_sample_rate == 16000) ? 3200 : 2304;
        int sd_reads = 0;
        int slices = 0;
        while (pcm_buffer_len <= (PCM_BUF_SIZE - max_frame_samples) && slices < 24) {
            if (read_buf_pos >= read_buf_len) {
                if (!audioFile || !audioFile.available() || sd_reads >= 3) break;
                int bytes_read = audioFile.read(read_buffer, sizeof(read_buffer));
                if (bytes_read <= 0) break;
                read_buf_pos = 0;
                read_buf_len = bytes_read;
                current_file_position = audioFile.position();
                sd_reads++;
            }
            int chunk = read_buf_len - read_buf_pos;
            if (chunk > MP3_FEED_SLICE) chunk = MP3_FEED_SLICE;
            decoder.write(read_buffer + read_buf_pos, chunk);
            read_buf_pos += chunk;
            slices++;
        }

        if (audioFile && !audioFile.available() && read_buf_pos >= read_buf_len && pcm_buffer_len == 0) {
            song_finished = true;
        }

        xSemaphoreGive(audio_mutex);
    } else if (!sd_browsing_active || !is_decoder_active) {
        // Mutex is held by stop_playback / play_song / seek: do not touch pcm_buffer
        return 0;
    }

    int32_t frames_to_provide = (pcm_buffer_len / 2 < frame_count) ? pcm_buffer_len / 2 : frame_count;

    if (frames_to_provide > 0) {
        int32_t rpos = pcm_read_pos;
        for (int i = 0; i < frames_to_provide; i++) {
            frame[i].channel1 = pcm_buffer[rpos];
            rpos = (rpos + 1) & PCM_BUF_MASK;
            frame[i].channel2 = pcm_buffer[rpos];
            rpos = (rpos + 1) & PCM_BUF_MASK;
        }
        pcm_read_pos = rpos;
        pcm_buffer_len -= (frames_to_provide * 2);
    }

    return frames_to_provide;
}

void pcm_data_callback(MP3FrameInfo &info, short *pcm_buffer_cb, size_t len, void *ref) {
    diag_sample_rate = info.samprate;
    diag_bits_per_sample = info.bitsPerSample;
    diag_channels = info.nChans;
    diag_bitrate = info.bitrate;

    // Fast 16-band audio spectrum analyzer computation directly from PCM stream (only while display is active)
    if (is_display_on && is_playing && len >= 32) {
        int step = len / 16;
        for (int b = 0; b < 16; b++) {
            int32_t sum = 0;
            int count = (step > 16) ? 16 : step;
            for (int k = 0; k < count; k++) {
                sum += abs(pcm_buffer_cb[b * step + k]);
            }
            int avg = sum / count;
            int target = map(constrain(avg, 100, 14000), 100, 14000, 1, 16);
            spectrum_levels[b] = (spectrum_levels[b] + target) / 2;
        }
    }

    int space_left = PCM_BUF_SIZE - pcm_buffer_len;
    if (space_left < 2 || len == 0) return;

    int sr = (info.samprate > 0) ? info.samprate : 44100;
    int ch = (info.nChans == 1) ? 1 : 2;

    if (sr == 44100 && ch == 2) {
        // Fast path: native 44.1kHz stereo (zero resampling overhead)
        int samples_to_copy = ((int)len <= space_left) ? (int)len : space_left;
        samples_to_copy &= ~1; // Keep stereo L/R alignment
        if (samples_to_copy > 0) {
            int first_part = PCM_BUF_SIZE - pcm_write_pos;
            if (first_part > samples_to_copy) first_part = samples_to_copy;
            memcpy(pcm_buffer + pcm_write_pos, pcm_buffer_cb, first_part * sizeof(int16_t));
            int second_part = samples_to_copy - first_part;
            if (second_part > 0) {
                memcpy(pcm_buffer, pcm_buffer_cb + first_part, second_part * sizeof(int16_t));
            }
            pcm_write_pos = (pcm_write_pos + samples_to_copy) & PCM_BUF_MASK;
            pcm_buffer_len += samples_to_copy;
        }
    } else if (sr == 44100 && ch == 1) {
        // 44.1kHz mono -> duplicate each sample to stereo (L, R)
        int in_frames = (int)len;
        int max_frames = space_left / 2;
        if (in_frames > max_frames) in_frames = max_frames;
        int32_t wpos = pcm_write_pos;
        for (int i = 0; i < in_frames; i++) {
            int16_t s = pcm_buffer_cb[i];
            pcm_buffer[wpos] = s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
            pcm_buffer[wpos] = s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
        }
        pcm_write_pos = wpos;
        pcm_buffer_len += (in_frames * 2);
    } else if (ch == 2) {
        // Fast branch-free non-44.1kHz stereo resampler (48kHz, 32kHz, 22.05kHz -> 44.1kHz stereo)
        int in_frames = (int)len / 2;
        if (in_frames <= 0) return;

        uint32_t step = (uint32_t)(((uint64_t)sr << 16) / 44100ULL);
        if (step == 0) step = 65536;

        uint32_t limit = (uint32_t)in_frames << 16;
        int32_t wpos = pcm_write_pos;
        int written = 0;

        int32_t prev_l = resamp_has_prev ? resamp_prev_l : pcm_buffer_cb[0];
        int32_t prev_r = resamp_has_prev ? resamp_prev_r : pcm_buffer_cb[1];
        int32_t first_l = pcm_buffer_cb[0];
        int32_t first_r = pcm_buffer_cb[1];
        while (resamp_phase < 65536 && space_left >= 2) {
            int32_t frac = (int32_t)(resamp_phase & 0xFFFF);
            pcm_buffer[wpos] = (int16_t)(prev_l + (((first_l - prev_l) * frac) >> 16));
            wpos = (wpos + 1) & PCM_BUF_MASK;
            pcm_buffer[wpos] = (int16_t)(prev_r + (((first_r - prev_r) * frac) >> 16));
            wpos = (wpos + 1) & PCM_BUF_MASK;
            written += 2;
            space_left -= 2;
            resamp_phase += step;
        }

        while (resamp_phase < limit && space_left >= 2) {
            uint32_t idx2 = (resamp_phase >> 16) << 1;
            int32_t frac = (int32_t)(resamp_phase & 0xFFFF);
            int32_t l0 = pcm_buffer_cb[idx2 - 2];
            int32_t r0 = pcm_buffer_cb[idx2 - 1];
            int32_t l1 = pcm_buffer_cb[idx2];
            int32_t r1 = pcm_buffer_cb[idx2 + 1];

            pcm_buffer[wpos] = (int16_t)(l0 + (((l1 - l0) * frac) >> 16));
            wpos = (wpos + 1) & PCM_BUF_MASK;
            pcm_buffer[wpos] = (int16_t)(r0 + (((r1 - r0) * frac) >> 16));
            wpos = (wpos + 1) & PCM_BUF_MASK;
            written += 2;
            space_left -= 2;
            resamp_phase += step;
        }

        pcm_write_pos = wpos;
        pcm_buffer_len += written;

        resamp_prev_l = pcm_buffer_cb[(in_frames - 1) * 2];
        resamp_prev_r = pcm_buffer_cb[(in_frames - 1) * 2 + 1];
        resamp_has_prev = true;
        resamp_phase = (resamp_phase >= limit) ? (resamp_phase - limit) : 0;
    } else {
        // Non-44.1kHz mono resampler -> 44.1kHz stereo
        int in_frames = (int)len;
        if (in_frames <= 0) return;

        uint32_t step = (uint32_t)(((uint64_t)sr << 16) / 44100ULL);
        if (step == 0) step = 65536;

        uint32_t limit = (uint32_t)in_frames << 16;
        int32_t wpos = pcm_write_pos;
        int written = 0;

        int32_t prev_s = resamp_has_prev ? resamp_prev_l : pcm_buffer_cb[0];
        int32_t first_s = pcm_buffer_cb[0];
        while (resamp_phase < 65536 && space_left >= 2) {
            int32_t frac = (int32_t)(resamp_phase & 0xFFFF);
            int16_t out_s = (int16_t)(prev_s + (((first_s - prev_s) * frac) >> 16));
            pcm_buffer[wpos] = out_s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
            pcm_buffer[wpos] = out_s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
            written += 2;
            space_left -= 2;
            resamp_phase += step;
        }

        while (resamp_phase < limit && space_left >= 2) {
            uint32_t idx = resamp_phase >> 16;
            int32_t frac = (int32_t)(resamp_phase & 0xFFFF);
            int32_t s0 = pcm_buffer_cb[idx - 1];
            int32_t s1 = pcm_buffer_cb[idx];
            int16_t out_s = (int16_t)(s0 + (((s1 - s0) * frac) >> 16));

            pcm_buffer[wpos] = out_s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
            pcm_buffer[wpos] = out_s;
            wpos = (wpos + 1) & PCM_BUF_MASK;
            written += 2;
            space_left -= 2;
            resamp_phase += step;
        }

        pcm_write_pos = wpos;
        pcm_buffer_len += written;

        resamp_prev_l = pcm_buffer_cb[in_frames - 1];
        resamp_prev_r = resamp_prev_l;
        resamp_has_prev = true;
        resamp_phase = (resamp_phase >= limit) ? (resamp_phase - limit) : 0;
    }
}

// =========================================================================
// Dynamic Text & Marquee for 320x240 Color Display
// =========================================================================
void draw_dynamic_text(String text, int y, int x_offset, int max_width, bool allow_scroll, int line_index, uint16_t text_color = WA_TEXT_GREEN, uint16_t bg_color = WA_BG) {
    if (line_index >= MAX_MARQUEE_LINES) return;

    text = sanitize_utf8_to_ascii(text);
    tft.setTextWrap(false);
    int text_width = tft.textWidth(text);
    int font_h = tft.fontHeight();
    if (font_h <= 0) font_h = 8;

    if (text_width <= max_width) {
        // Fits entirely within allocated space without scrolling
        tft.setViewport(x_offset, y, max_width, font_h, false);
        tft.setTextColor(text_color, bg_color);
        tft.drawString(text, x_offset, y);
        if (max_width > text_width) {
            tft.fillRect(x_offset + text_width, y, max_width - text_width, font_h, bg_color);
        }
        tft.resetViewport();
        is_marquee_active[line_index] = false;
    } else if (allow_scroll) {
        // Text is longer than max_width: smooth, bounded marquee scrolling
        String scroll_str = text + "    ***    ";
        int full_scroll_width = tft.textWidth(scroll_str);
        if (full_scroll_width <= 0) full_scroll_width = 1;

        unsigned long now = millis();
        if (!is_marquee_active[line_index] || marquee_text[line_index] != text) {
            is_marquee_active[line_index] = true;
            marquee_start_time[line_index] = now;
            marquee_text[line_index] = text;
        }

        unsigned long elapsed = now - marquee_start_time[line_index];
        const unsigned long PAUSE_MS = 1500; // Hold at start for 1.5s
        int px_offset = 0;
        if (elapsed > PAUSE_MS) {
            unsigned long scroll_time = elapsed - PAUSE_MS;
            px_offset = (scroll_time / 35) % full_scroll_width; // ~28 px/s
        }

        int char_start = px_offset / 6;
        int sub_pixel = px_offset % 6; // 0 to 5
        int visible_char_count = (max_width / 6) + 2;

        int str_len = scroll_str.length();
        String display_chunk = "";
        display_chunk.reserve(visible_char_count + 1);

        for (int c = 0; c < visible_char_count; c++) {
            int idx = (char_start + c) % str_len;
            display_chunk += scroll_str[idx];
        }

        // Hardware clipping viewport strictly contains rendering inside its allocated space
        tft.setViewport(x_offset, y, max_width, font_h, false);
        tft.setTextColor(text_color, bg_color);
        tft.drawString(display_chunk, x_offset - sub_pixel, y);
        tft.resetViewport();
    } else {
        // Scrolling disabled: truncate with ellipsis
        String truncated = text;
        while (truncated.length() > 0 && tft.textWidth(truncated + "...") > max_width) {
            truncated = truncated.substring(0, truncated.length() - 1);
        }
        tft.setViewport(x_offset, y, max_width, font_h, false);
        tft.setTextColor(text_color, bg_color);
        tft.drawString(truncated + "...", x_offset, y);
        int drawn_w = tft.textWidth(truncated + "...");
        if (max_width > drawn_w) {
            tft.fillRect(x_offset + drawn_w, y, max_width - drawn_w, font_h, bg_color);
        }
        tft.resetViewport();
        is_marquee_active[line_index] = false;
    }
}

// =========================================================================
// List Scrolling Calculator
// =========================================================================
void calculate_scroll_offset(int &selected_item, int item_count, int &scroll_offset, int visible_lines) {
    if (item_count <= 0) {
        selected_item = 0;
        scroll_offset = 0;
        return;
    }

    if (selected_item >= item_count) {
        selected_item = 0;
    } else if (selected_item < 0) {
        selected_item = item_count - 1;
    }

    if (item_count <= visible_lines) {
        scroll_offset = 0;
        return;
    }

    int center_offset = visible_lines / 2;
    if (selected_item < scroll_offset + center_offset) {
        scroll_offset = selected_item - center_offset;
    } else if (selected_item >= scroll_offset + visible_lines - center_offset) {
        scroll_offset = selected_item - (visible_lines - 1 - center_offset);
    }

    if (scroll_offset < 0) scroll_offset = 0;
    if (scroll_offset > item_count - visible_lines) {
        scroll_offset = item_count - visible_lines;
    }
}

// =========================================================================
// Winamp Authentic UI Component Drawing Helpers
// =========================================================================
void draw_touch_button(int x, int y, int w, int h, const char* label, bool active = false, bool disabled = false) {
    uint16_t fill_color = disabled ? 0x18C3 : (active ? (strcmp(label, "SURE?") == 0 ? 0x8000 : 0x2124) : 0x3186);
    uint16_t border_hi = disabled ? 0x2124 : (active ? 0x10A2 : 0x9CD3);
    uint16_t border_lo = disabled ? 0x2124 : (active ? 0x9CD3 : 0x10A2);
    uint16_t text_color;
    if (disabled) {
        text_color = 0x4A49; // Dim grey
    } else if (strcmp(label, "SURE?") == 0) {
        text_color = 0xFFE0; // Warning bright yellow
    } else if (strcmp(label, "DELETE") == 0) {
        text_color = 0xFBE0; // Peach / orange
    } else if (active) {
        text_color = 0x07E0;
    } else if (strcmp(label, "SELECT") == 0 || strcmp(label, "CONNECT") == 0) {
        text_color = 0x07E0;
    } else {
        text_color = 0xFFFF;
    }

    tft.fillRect(x, y, w, h, fill_color);
    tft.drawFastHLine(x, y, w, border_hi);
    tft.drawFastVLine(x, y, h, border_hi);
    tft.drawFastHLine(x, y + h - 1, w, border_lo);
    tft.drawFastVLine(x + w - 1, y, h, border_lo);

    tft.setTextSize(1);
    tft.setTextColor(text_color, fill_color);
    int text_w = tft.textWidth(label);
    int text_h = tft.fontHeight();
    tft.drawString(label, x + (w - text_w) / 2, y + (h - text_h) / 2);
}

const uint8_t winamp_seg_table[10] = {
    0b00111111, // 0
    0b00000110, // 1
    0b01011011, // 2
    0b01001111, // 3
    0b01100110, // 4
    0b01101101, // 5
    0b01111101, // 6
    0b00000111, // 7
    0b01111111, // 8
    0b01101111  // 9
};

void draw_winamp_digit(int x, int y, int d, uint16_t lit_col = 0x07E0, uint16_t dim_col = WA_LED_DIM) {
    uint8_t seg = (d >= 0 && d <= 9) ? winamp_seg_table[d] : 0;
    tft.fillRect(x + 1, y, 7, 2, (seg & 1) ? lit_col : dim_col);
    tft.fillRect(x + 7, y + 1, 2, 6, (seg & 2) ? lit_col : dim_col);
    tft.fillRect(x + 7, y + 8, 2, 6, (seg & 4) ? lit_col : dim_col);
    tft.fillRect(x + 1, y + 13, 7, 2, (seg & 8) ? lit_col : dim_col);
    tft.fillRect(x, y + 8, 2, 6, (seg & 16) ? lit_col : dim_col);
    tft.fillRect(x, y + 1, 2, 6, (seg & 32) ? lit_col : dim_col);
    tft.fillRect(x + 1, y + 7, 7, 2, (seg & 64) ? lit_col : dim_col);
}

void draw_winamp_time(uint32_t sec, bool force_redraw = false) {
    if (sec == last_drawn_elapsed_seconds && is_playing == last_drawn_playing_state && !force_redraw) {
        return;
    }
    last_drawn_elapsed_seconds = sec;
    last_drawn_playing_state = is_playing;

    int m = sec / 60;
    int s = sec % 60;
    int d0 = (m / 10) % 10;
    int d1 = m % 10;
    int d2 = (s / 10) % 10;
    int d3 = s % 10;

    int y = 23;
    draw_winamp_digit(14, y, d0);
    draw_winamp_digit(25, y, d1);

    tft.fillRect(36, y + 4, 2, 2, 0x07E0);
    tft.fillRect(36, y + 10, 2, 2, 0x07E0);

    draw_winamp_digit(40, y, d2);
    draw_winamp_digit(51, y, d3);

    // Play/Pause indicator
    tft.fillRect(64, 22, 16, 17, TFT_BLACK);
    if (is_playing) {
        tft.fillTriangle(66, 25, 66, 35, 75, 30, 0x07E0);
    } else if (paused_song_position > 0) {
        tft.fillRect(66, 25, 3, 10, 0xFDA0);
        tft.fillRect(72, 25, 3, 10, 0xFDA0);
    }
}

void draw_spectrum_analyzer(bool force_redraw = false) {
    int base_x = 15;
    int base_y = 64;
    if (force_redraw) {
        tft.fillRect(9, 44, 75, 22, TFT_BLACK);
        for (int b = 0; b < 16; b++) {
            last_drawn_spectrum[b] = -1;
            peak_levels[b] = 0;
        }
    }
    for (int b = 0; b < 16; b++) {
        int target_h = is_playing ? spectrum_levels[b] : 0;
        if (target_h > 16) target_h = 16;

        if (target_h >= peak_levels[b]) {
            peak_levels[b] = target_h;
            peak_decay[b] = 0;
        } else {
            peak_decay[b]++;
            if (peak_decay[b] > 2 && peak_levels[b] > 0) {
                peak_levels[b]--;
                peak_decay[b] = 0;
            }
        }

        int prev_h = last_drawn_spectrum[b];
        if (target_h != prev_h || force_redraw) {
            last_drawn_spectrum[b] = target_h;
            int bx = base_x + b * 4;

            for (int r = 1; r <= 16; r++) {
                int py = base_y - r;
                if (r <= target_h) {
                    uint16_t col;
                    if (r <= 8) col = 0x07E0;
                    else if (r <= 12) col = 0xFFE0;
                    else col = 0xF800;
                    tft.drawFastHLine(bx, py, 3, col);
                } else {
                    tft.drawFastHLine(bx, py, 3, TFT_BLACK);
                }
            }

            if (peak_levels[b] > 0) {
                int py = base_y - peak_levels[b];
                tft.drawFastHLine(bx, py, 3, 0xCE79);
            }
        }
    }
}

void draw_progress_seeker(bool force_redraw = false) {
    if (current_file_size == 0) return;

    int track_x = 6;
    int track_y = 72;
    int track_w = 308;

    float progress = (float)current_file_position / (float)current_file_size;
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;

    int cur_knob_x = track_x + (int)(progress * (track_w - THUMB_PROGRESS_W));

    if (cur_knob_x != last_drawn_seeker_x || force_redraw) {
        if (last_drawn_seeker_x >= 0 && last_drawn_seeker_x != cur_knob_x) {
            restore_bg_region(last_drawn_seeker_x, track_y, THUMB_PROGRESS_W, THUMB_PROGRESS_H);
        }

        tft.setSwapBytes(true);
        tft.pushImage(cur_knob_x, track_y, THUMB_PROGRESS_W, THUMB_PROGRESS_H, thumb_progress);

        last_drawn_seeker_x = cur_knob_x;
    }
}

void init_shuffle_order(int current_idx) {
    int total = active_playlist_files.empty() ? current_playlist_files.size() : active_playlist_files.size();
    shuffle_order.clear();
    shuffle_pos = 0;
    if (total == 0) return;

    shuffle_order.resize(total);
    for (int i = 0; i < total; i++) {
        shuffle_order[i] = i;
    }

    if (total <= 1) return;

    // Fisher-Yates shuffle using hardware RNG esp_random()
    for (int i = total - 1; i > 0; i--) {
        int j = esp_random() % (i + 1);
        std::swap(shuffle_order[i], shuffle_order[j]);
    }

    // Keep current track at index 0 so playback continues smoothly
    if (current_idx >= 0 && current_idx < total) {
        for (int i = 0; i < total; i++) {
            if (shuffle_order[i] == current_idx) {
                std::swap(shuffle_order[0], shuffle_order[i]);
                break;
            }
        }
    }
    shuffle_pos = 0;
}

void sync_shuffle_position(int track_idx) {
    if (!is_shuffle_enabled || shuffle_order.empty()) return;
    for (size_t i = 0; i < shuffle_order.size(); i++) {
        if (shuffle_order[i] == track_idx) {
            shuffle_pos = (int)i;
            return;
        }
    }
}

void draw_player_shuffle_button() {
    tft.setSwapBytes(true);
    tft.pushImage(275, 88, BTN_SHUF_W, BTN_SHUF_H, is_shuffle_enabled ? btn_shuf_on : btn_shuf_off);
}

void draw_player_transport_buttons() {
    tft.setSwapBytes(true);
    tft.pushImage(6, 88, BTN_PREV_W, BTN_PREV_H, btn_prev);
    tft.pushImage(60, 88, BTN_PLAY_W, BTN_PLAY_H, is_playing ? btn_pause : btn_play);
    tft.pushImage(114, 88, BTN_STOP_W, BTN_STOP_H, btn_stop);
    tft.pushImage(168, 88, BTN_NEXT_W, BTN_NEXT_H, btn_next);
    tft.pushImage(222, 88, BTN_BACK_W, BTN_BACK_H, btn_back);
    draw_player_shuffle_button();
}

void draw_player_fav_button(bool is_fav) {
    uint16_t plate_bg = 0x2968;
    uint16_t rib_hi   = 0x73EE;
    uint16_t rib_lo   = 0x18E4;

    int btn_x = 274;
    int btn_y = 51;
    int btn_w = 35;
    int btn_h = 14;

    tft.fillRect(btn_x, btn_y, btn_w, btn_h, plate_bg);
    tft.drawFastHLine(btn_x, btn_y, btn_w, rib_hi);
    tft.drawFastVLine(btn_x, btn_y, btn_h, rib_hi);
    tft.drawFastHLine(btn_x, btn_y + btn_h - 1, btn_w, rib_lo);
    tft.drawFastVLine(btn_x + btn_w - 1, btn_y, btn_h, rib_lo);

    uint16_t fav_color = is_fav ? 0xFFE0 : 0x7BEF; // Bright Yellow vs Dim Silver

    // 8x8 Star icon at (277, 54)
    tft.drawBitmap(btn_x + 3, btn_y + 3, star_icon, 8, 8, fav_color);

    // Text "FAV" at (287, 54)
    tft.setTextColor(fav_color, plate_bg);
    tft.setTextSize(1);
    tft.drawString("FAV", btn_x + 13, btn_y + 3);
}

void draw_player_playlist_rows() {
    int track_total = current_playlist_files.size();
    if (track_total == 0) {
        for (int i = 0; i < 5; i++) {
            tft.fillRect(6, 109 + i * 22, 308, 20, TFT_BLACK);
        }
        tft.setTextColor(WA_TEXT_CYAN, TFT_BLACK);
        tft.setTextSize(1);
        tft.drawString("Favourites list is empty.", 20, 135);
        tft.drawString("Play any song and tap [FAV] to add!", 20, 155);
        return;
    }
    if (current_playlist_files.is_fav_backed()) {
        fav_cache_preload_window(player_scroll_offset);
    }
    for (int i = 0; i < 5; i++) {
        int idx = player_scroll_offset + i;
        int y_pos = 109 + i * 22;
        if (idx >= track_total) {
            tft.fillRect(6, y_pos, 308, 20, TFT_BLACK);
            continue;
        }

        bool is_sel = (idx == selected_song_in_player);
        bool is_cur_playing = is_viewing_active_playlist() && (idx == active_song_index && is_playing);
        bool is_fav = is_song_in_favourites(current_playlist_files[idx].path);

        String sname = current_playlist_files[idx].path;
        int slash = sname.lastIndexOf('/');
        if (slash != -1) sname = sname.substring(slash + 1);
        sname.replace(".mp3", "");
        sname.replace(".wav", "");

        uint16_t row_bg = is_sel ? WA_SELECT_BLUE : TFT_BLACK;
        uint16_t text_col = is_sel ? WA_TEXT_WHITE : WA_TEXT_GREEN;

        tft.fillRect(6, y_pos, 308, 20, row_bg);
        if (is_sel) {
            tft.drawRect(6, y_pos, 308, 20, WA_SELECT_LINE);
        }

        String prefix = is_cur_playing ? (is_sel ? ">* " : " * ") : (is_sel ? ">  " : "   ");
        String full_title = prefix + String(idx + 1) + ". " + sname;

        int text_max_w = is_fav ? 280 : 285;
        draw_dynamic_text(full_title, y_pos + 5, 12, text_max_w, is_sel, i + 2, text_col, row_bg);

        if (is_fav) {
            tft.drawBitmap(296, y_pos + 6, star_icon, 8, 8, 0xFFE0);
        }
    }
}

void restore_bg_region(int rx, int ry, int rw, int rh) {
    const uint16_t* bg = (currentState == PLAYER) ? winamp_bg_player : winamp_bg_list;
    tft.setSwapBytes(true);
    for (int y = ry; y < ry + rh; y++) {
        if (y >= 0 && y < SCREEN_HEIGHT) {
            tft.pushImage(rx, y, rw, 1, bg + (y * SCREEN_WIDTH + rx));
        }
    }
}

// =========================================================================
// Battery Voltage & Percentage Estimation (Hardware ADC on GPIO 34 BAT_ADC)
// =========================================================================
// ESP32-32E (E32R28T) onboard voltage divider: R2=100k, R3=100k -> 1:2 ratio
#define BATTERY_DIVIDER_NUM      2
#define BATTERY_DIVIDER_DEN      1
#define USB_HIGH_ENTER_MV        4195  // Above this (sustained), TP4054 is holding BAT+ on USB (100% full)
#define USB_UNPLUG_DROP_MV       35    // Sustained 2s drop below charging EMA when USB is disconnected (25mV when FULL)
#define USB_UNPLUG_PEAK_MV       55    // Sustained 3s drop below charging EMA peak (tolerates TP4054 thermal foldback)
#define USB_PLUG_JUMP_MV         40    // Sustained 3s upward jump when USB plugs into low-IR 1S LiPo
#define USB_PLUG_BIG_JUMP_MV     100   // Sustained 3s upward jump threshold during load-decrease cooldown
#define USB_PLUG_CLIMB_MV        16    // Sustained 8s EMA climb above steady-load floor (fast boot-on-USB detect)
#define USB_FULL_ENTER_MV        4195   // Reached 100% full charge on USB (~4.20V, immediate) -> static green
#define USB_FULL_PLATEAU_MV      4180   // CV plateau floor (switches to FULL if flat +-3mV for 5 min)
#define USB_FULL_PLATEAU_MS      300000 // 5 minutes flat at >= 4180mV -> 100% full charge on USB
#define USB_FULL_STANDBY_MIN_MV  4120   // TP4054 standby relaxation floor while still on USB (stays FULL above this)
#define USB_LOAD_COOLDOWN_MS     15000  // Ignore small (<100mV) voltage rebound for 15s after load decreases
#define USB_PLUG_INSTANT_STEP_MV 35     // Sharp single-sample upward jump (USB plug-in) breaks rebound cooldown early
#define USB_CHARGE_OFFSET_MV     105    // TP4054 charging overpotential vs under-load discharge curve (~105mV)

int current_battery_pct = 100;
uint16_t current_battery_mv = 0;
uint16_t last_displayed_battery_mv = 0;
bool is_usb_charging = false;
bool is_usb_full = false;
uint8_t bat_charge_anim_step = 0;
unsigned long bat_pct_peek_until = 0;

int mv_to_battery_percentage(uint16_t mv) {
    if (mv >= 4080) return 100;
    if (mv <= 3300) return 0;

    // 1S LiPo discharge curve calibrated under ~150-250mA ESP32+BT+LCD load on E32R28T
    struct LiPoPoint {
        uint16_t mv;
        uint8_t pct;
    };

    static const LiPoPoint curve[] = {
        {4080, 100},
        {4010, 90},
        {3940, 80},
        {3875, 70},
        {3820, 60},
        {3775, 50},
        {3730, 40},
        {3680, 30},
        {3620, 20},
        {3540, 10},
        {3420, 5},
        {3300, 0}
    };

    const int num_points = sizeof(curve) / sizeof(curve[0]);
    for (int i = 0; i < num_points - 1; i++) {
        if (mv >= curve[i + 1].mv) {
            uint16_t v_high = curve[i].mv;
            uint16_t v_low = curve[i + 1].mv;
            uint8_t p_high = curve[i].pct;
            uint8_t p_low = curve[i + 1].pct;
            return p_low + ((mv - v_low) * (p_high - p_low)) / (v_high - v_low);
        }
    }
    return 0;
}

uint16_t read_raw_battery_millivolts() {
    // Take 16 rapid calibrated samples and compute a trimmed mean (drop 2 lowest & 2 highest)
    // to reject Bluetooth RF bursts and backlight PWM switching noise.
    constexpr int NUM_SAMPLES = 16;
    uint32_t samples[NUM_SAMPLES];
    for (int i = 0; i < NUM_SAMPLES; i++) {
        samples[i] = analogReadMilliVolts(BATTERY_ADC_PIN);
    }
    std::sort(samples, samples + NUM_SAMPLES);

    uint32_t sum = 0;
    for (int i = 2; i < NUM_SAMPLES - 2; i++) {
        sum += samples[i];
    }
    uint32_t pin_mv = sum / (NUM_SAMPLES - 4);
    return (uint16_t)((pin_mv * BATTERY_DIVIDER_NUM) / BATTERY_DIVIDER_DEN);
}

void update_battery_reading(bool force_immediate) {
    static uint32_t ema_mv = 0;
    static uint16_t prev_raw_mv = 0;
    static uint16_t baseline_bat_mv = 0;
    static uint16_t min_bat_mv = 0;
    static uint16_t peak_mv_while_charging = 0;
    static uint16_t full_plateau_ref_mv = 0;
    static unsigned long full_plateau_start_ms = 0;
    static unsigned long load_cooldown_until_ms = 0;
    static uint8_t high_mv_streak = 0;
    static uint8_t jump_mv_streak = 0;
    static uint8_t climb_mv_streak = 0;
    static uint8_t unplug_drop_streak = 0;
    static uint8_t unplug_peak_streak = 0;
    static bool last_disp_on = true;
    static bool last_disp_dim = false;
    static bool last_playing_state = false;

    unsigned long now = millis();
    uint16_t raw_mv = read_raw_battery_millivolts();
    bool prev_charging = is_usb_charging;
    bool prev_usb_full = is_usb_full;

    // Detect load-decrease transitions (display sleep/dim or playback pause).
    // Turning the screen OFF causes a 15-40mV LiPo rebound over ~5-15s that must NOT trigger USB.
    // Turning the screen ON increases load (voltage drops), so it NEVER starts a rebound cooldown!
    bool disp_turned_off = (last_disp_on && !is_display_on);
    bool disp_dimmed     = (!last_disp_dim && is_display_dimmed);
    bool disp_woke_on    = (!last_disp_on && is_display_on);
    bool playback_paused = (last_playing_state && !is_playing);
    bool chg_mode_req    = charging_mode_cooldown_req;
    bool load_decreased  = disp_turned_off || disp_dimmed || playback_paused || chg_mode_req;
    charging_mode_cooldown_req = false;
    last_disp_on = is_display_on;
    last_disp_dim = is_display_dimmed;
    last_playing_state = is_playing;

    if (load_decreased) {
        load_cooldown_until_ms = now + USB_LOAD_COOLDOWN_MS;
        jump_mv_streak = 0;
        climb_mv_streak = 0;
        if (!is_usb_charging && (baseline_bat_mv == 0 || chg_mode_req)) {
            baseline_bat_mv = raw_mv;
            min_bat_mv = raw_mv;
        }
    }

    bool in_cooldown = (now < load_cooldown_until_ms);
    // A sharp single-sample upward step (>=35mV in 1s) cannot come from gradual LiPo rebound;
    // break cooldown immediately so plugging in USB right after stopping playback or entering Charging Mode is caught.
    if (in_cooldown && !is_usb_charging && !load_decreased &&
        prev_raw_mv > 0 && ((int)raw_mv - (int)prev_raw_mv) >= USB_PLUG_INSTANT_STEP_MV) {
        load_cooldown_until_ms = 0;
        in_cooldown = false;
    }

    // 1. Detect USB / TP4054 charging vs battery-only discharge
    if (force_immediate) {
        high_mv_streak = 0;
        jump_mv_streak = 0;
        climb_mv_streak = 0;
        unplug_drop_streak = 0;
        unplug_peak_streak = 0;
        // Always start in battery mode on manual/boot check; USB must prove itself under load
        is_usb_charging = false;
        is_usb_full = false;
        baseline_bat_mv = raw_mv;
        min_bat_mv = raw_mv;
    } else if (is_usb_charging) {
        // Already in USB mode: detect true USB unplug using smoothed EMA (immune to 1-sample upward ADC spikes
        // and gradual ~20-35mV TP4054 thermal-regulation foldback).
        int drop_below_ema = (ema_mv > 0) ? ((int)ema_mv - (int)raw_mv) : 0;
        int drop_thresh = is_usb_full ? 25 : USB_UNPLUG_DROP_MV;
        if (drop_below_ema >= drop_thresh) {
            unplug_drop_streak++;
        } else {
            unplug_drop_streak = 0;
        }
        bool sharp_drop = (unplug_drop_streak >= 2);

        // If waking the screen causes an instant >= 15mV sag below EMA, Q3 is ON (battery powering backlight -> NOT on USB!)
        bool wake_sag = (disp_woke_on && drop_below_ema >= 15);

        if (is_usb_full || raw_mv < USB_FULL_ENTER_MV) {
            if (peak_mv_while_charging > 0 && ((int)peak_mv_while_charging - (int)raw_mv) >= USB_UNPLUG_PEAK_MV) {
                unplug_peak_streak++;
            } else {
                unplug_peak_streak = 0;
            }
            bool dropped_from_peak = (unplug_peak_streak >= 3);
            // Once full, TP4054 shuts off its charger FET and lets BAT+ relax gently down to ~4120mV.
            // Exit FULL standby cleanly if unplugged (sustained EMA/peak drop, wake sag, or discharge below 4120mV).
            bool below_standby_floor = (is_usb_full && raw_mv < USB_FULL_STANDBY_MIN_MV);
            if (sharp_drop || dropped_from_peak || wake_sag || below_standby_floor) {
                is_usb_charging = false;
                is_usb_full = false;
                unplug_drop_streak = 0;
                unplug_peak_streak = 0;
            }
        } else {
            unplug_peak_streak = 0;
        }
    } else {
        unplug_drop_streak = 0;
        unplug_peak_streak = 0;
        // Currently on battery power: unified USB plug-in detection for both Normal Mode and Charging Mode
        if (raw_mv >= USB_HIGH_ENTER_MV && (prev_raw_mv == 0 || (int)raw_mv >= (int)prev_raw_mv - 1)) {
            high_mv_streak++;
            if (high_mv_streak >= 5) {
                is_usb_charging = true;
            }
        } else {
            high_mv_streak = 0;
            if (baseline_bat_mv > 0) {
                int delta_mv = (int)raw_mv - (int)baseline_bat_mv;
                int required_jump = in_cooldown ? USB_PLUG_BIG_JUMP_MV : USB_PLUG_JUMP_MV;

                if (delta_mv >= required_jump) {
                    jump_mv_streak++;
                    if (jump_mv_streak >= 3) {
                        is_usb_charging = true;
                    }
                } else {
                    jump_mv_streak = 0;
                    if (in_cooldown) {
                        // Track gradual LiPo rebound immediately during 15s load-decrease cooldown
                        baseline_bat_mv = raw_mv;
                    } else if (raw_mv < baseline_bat_mv) {
                        // Follow downward discharge smoothly, but do NOT chase slow upward charging!
                        baseline_bat_mv = (uint16_t)(((uint32_t)baseline_bat_mv * 7 + raw_mv) / 8);
                    }
                }
            } else {
                jump_mv_streak = 0;
                baseline_bat_mv = raw_mv;
            }

            // Steady-load upward climb check (catches ultra-low-IR cells & boot-already-on-USB charging)
            if (!is_usb_charging && !in_cooldown && ema_mv > 0 && min_bat_mv > 0) {
                if (((int)ema_mv - (int)min_bat_mv) >= USB_PLUG_CLIMB_MV) {
                    climb_mv_streak++;
                    if (climb_mv_streak >= 8) {
                        is_usb_charging = true;
                    }
                } else {
                    climb_mv_streak = 0;
                }
            } else {
                climb_mv_streak = 0;
            }
        }
    }

    // 2. Update EMA (snap immediately on boot, manual refresh, or USB plug/unplug transition)
    bool mode_changed = (is_usb_charging != prev_charging);
    if (ema_mv == 0 || force_immediate || mode_changed) {
        ema_mv = raw_mv;
    } else {
        ema_mv = (ema_mv * 7 + raw_mv) / 8;
    }

    current_battery_mv = (uint16_t)ema_mv;
    prev_raw_mv = raw_mv;

    // 3. Track voltage floor/ceiling & 100% full-charge state
    if (is_usb_charging) {
        high_mv_streak = 0;
        jump_mv_streak = 0;
        climb_mv_streak = 0;
        min_bat_mv = 0;
        if (mode_changed || force_immediate || current_battery_mv > peak_mv_while_charging) {
            peak_mv_while_charging = current_battery_mv;
        }

        if (current_battery_mv >= USB_FULL_ENTER_MV) {
            if (!is_usb_full) {
                is_usb_full = true;
                Serial.printf("[Battery] USB charge complete / 100%% (%dmV) -> static green\n", current_battery_mv);
            }
        } else if (!is_usb_full && current_battery_mv >= USB_FULL_PLATEAU_MV) {
            if (mode_changed || full_plateau_start_ms == 0 ||
                abs((int)current_battery_mv - (int)full_plateau_ref_mv) > 3) {
                full_plateau_ref_mv = current_battery_mv;
                full_plateau_start_ms = now;
            } else if ((now - full_plateau_start_ms) >= USB_FULL_PLATEAU_MS) {
                is_usb_full = true;
                Serial.printf("[Battery] USB CV plateau complete / 100%% (%dmV) -> static green\n", current_battery_mv);
            }
        } else if (!is_usb_full) {
            full_plateau_start_ms = 0;
            full_plateau_ref_mv = 0;
        }
        if (mode_changed) {
            bat_charge_anim_step = 1;
            Serial.printf("[Battery] USB power detected (%dmV, %s)\n",
                          current_battery_mv, is_usb_full ? "FULL" : "CHARGING");
        }
    } else {
        is_usb_full = false;
        bat_pct_peek_until = 0;
        peak_mv_while_charging = 0;
        full_plateau_start_ms = 0;
        full_plateau_ref_mv = 0;
        if (mode_changed || force_immediate || baseline_bat_mv == 0) {
            baseline_bat_mv = current_battery_mv;
            min_bat_mv = current_battery_mv;
        } else if (in_cooldown && jump_mv_streak == 0) {
            // Re-anchor floor to the post-rebound resting voltage during load-decrease cooldown
            min_bat_mv = current_battery_mv;
        } else if (min_bat_mv == 0 || current_battery_mv < min_bat_mv) {
            // Under steady load, voltage floor only moves downward (never chases USB charging upward)
            min_bat_mv = current_battery_mv;
        }
        if (mode_changed) {
            Serial.printf("[Battery] Switched to battery power (%dmV)\n", current_battery_mv);
        }
    }

    int new_pct;
    if (is_usb_charging) {
        if (is_usb_full) {
            new_pct = 100;
        } else {
            // Subtract TP4054 charging voltage elevation so displayed % tracks actual cell SOC
            // smoothly up to 99%, snapping to 100% only once full-charge termination/plateau completes.
            uint16_t compensated_mv = (current_battery_mv > USB_CHARGE_OFFSET_MV)
                                          ? (current_battery_mv - USB_CHARGE_OFFSET_MV)
                                          : 0;
            new_pct = mv_to_battery_percentage(compensated_mv);
            if (new_pct > 99) new_pct = 99;
        }
    } else {
        new_pct = mv_to_battery_percentage(current_battery_mv);
    }

    bool full_changed = (is_usb_full != prev_usb_full);
    if (force_immediate || mode_changed || full_changed || last_displayed_battery_mv == 0) {
        current_battery_pct = new_pct;
        last_displayed_battery_mv = current_battery_mv;
    } else if (is_usb_charging && !is_usb_full) {
        // While charging, allow smooth 1% upward progress while ignoring 1% downward ADC jitter
        if (new_pct > current_battery_pct || (current_battery_pct - new_pct) >= 2) {
            current_battery_pct = new_pct;
            last_displayed_battery_mv = current_battery_mv;
        }
    } else {
        // Apply 15mV / >=2% hysteresis so boundary noise never flickers the footer percentage
        int mv_diff = abs((int)current_battery_mv - (int)last_displayed_battery_mv);
        if (abs(new_pct - current_battery_pct) >= 2 || mv_diff >= 15) {
            current_battery_pct = new_pct;
            last_displayed_battery_mv = current_battery_mv;
        }
    }
}

void update_charging_led() {
    if (!is_usb_charging) {
        // On battery power: keep onboard RGB LED completely OFF (zero drain)
        set_charging_led(0, 0);
        return;
    }

    if (is_usb_full) {
        // Charged (100%): calm steady green
        set_charging_led(0, 34);
        return;
    }

    // Active USB charging: smooth 2.4s breathing glow colored by charge status
    // Red (<25%) -> Orange (25-49%) -> Yellow (50-74%) -> Green (75-99%) -> Steady Green (100%)
    uint32_t phase = millis() % 2400;
    uint32_t tri = (phase < 1200) ? phase : (2400 - phase); // 0..1200
    // Quadratic ease for smooth organic breathing (range ~15%..100%)
    uint32_t breath_pct = 15 + (85 * tri * tri) / (1200UL * 1200UL);

    uint8_t r_base = 0, g_base = 0;
    if (current_battery_pct < 25) {
        r_base = 56; g_base = 0;   // Red (0-24%)
    } else if (current_battery_pct < 50) {
        r_base = 56; g_base = 12;  // Warm Orange (25-49%; green LED is ~3x brighter per mA)
    } else if (current_battery_pct < 75) {
        r_base = 50; g_base = 34;  // Yellow (50-74%)
    } else {
        r_base = 0;  g_base = 44;  // Breathing Green (75-99%)
    }

    uint8_t r = (uint8_t)((r_base * breath_pct) / 100);
    uint8_t g = (uint8_t)((g_base * breath_pct) / 100);
    set_charging_led(r, g);
}

void draw_battery_indicator(bool clear_bg, bool anim_only) {
    tft.setTextSize(1);
    const int cx = 160;

    bool peeking_pct = (bat_pct_peek_until > 0 && millis() < bat_pct_peek_until);
    char label_buf[8];
    if (is_usb_charging && !peeking_pct) {
        snprintf(label_buf, sizeof(label_buf), "USB");
    } else {
        snprintf(label_buf, sizeof(label_buf), "%d%%", current_battery_pct);
    }

    int text_w = tft.textWidth(label_buf);
    int total_w = 16 + 4 + text_w;
    int bx = cx - total_w / 2;
    int by = 226;

    if (!anim_only) {
        if (clear_bg) {
            // Clear center area: x=134 to 186, y=223 to 239 (52x16 px)
            restore_bg_region(134, 223, 52, 16);
        }

        uint16_t border_col = 0xBDD7; // Winamp classic silver/gray (180, 180, 180)

        // Outer battery rectangle (14x8) & dark interior
        tft.drawRect(bx, by, 14, 8, border_col);
        tft.fillRect(bx + 1, by + 1, 12, 6, TFT_BLACK);
        // Positive terminal nub (2x4)
        tft.fillRect(bx + 14, by + 2, 2, 4, border_col);

        // Label ("USB" or "XX%") in cyan blue matching BT device and volume
        tft.setTextColor(0x07FF);
        tft.drawString(label_buf, bx + 18, by);
    }

    // Inner gauge (10px wide x 4px high at bx+2, by+2)
    int fill_w = 0;
    uint16_t fill_col = 0x07E0;

    if (is_usb_charging && !is_usb_full) {
        // Active charging animation: cycles smoothly Red -> Yellow -> Green
        static const uint8_t anim_widths[7]  = {0, 2, 4, 6, 8, 10, 10};
        static const uint16_t anim_colors[7] = {
            TFT_BLACK, 0xF800, 0xF800, // Red
            0xFFE0, 0xFFE0,            // Yellow
            0x07E0, 0x07E0             // Green (brief hold at full)
        };
        uint8_t step = bat_charge_anim_step % 7;
        fill_w = anim_widths[step];
        fill_col = anim_colors[step];
    } else if (is_usb_charging && is_usb_full) {
        // 100% charged on USB: static full green
        fill_w = 10;
        fill_col = 0x07E0;
    } else {
        fill_w = (current_battery_pct * 10) / 100;
        fill_col = (current_battery_pct > 50) ? 0x07E0 :  // Green
                   (current_battery_pct > 20) ? 0xFFE0 :  // Yellow
                                                0xF800;   // Red
    }

    tft.fillRect(bx + 2, by + 2, 10, 4, TFT_BLACK);
    if (fill_w > 0) {
        tft.fillRect(bx + 2, by + 2, fill_w, 4, fill_col);
    }
}

// =========================================================================
// Dedicated Low-Power Charging Mode UI (Centered Larger Gauge + % on Black)
// =========================================================================
void draw_charging_mode_ui(bool full_redraw, bool anim_only) {
    // Centered larger Winamp-style battery icon: 88x40 body + 6x18 terminal nub (94x40 total)
    const int body_w = 88;
    const int body_h = 40;
    const int nub_w  = 6;
    const int nub_h  = 18;
    const int bx     = (SCREEN_WIDTH - (body_w + nub_w)) / 2; // 113
    const int by     = 108;
    const int inner_x = bx + 6;
    const int inner_y = by + 6;
    const int inner_w = body_w - 12; // 76 px
    const int inner_h = body_h - 12; // 28 px

    if (full_redraw) {
        // Clear lower half below splash logo cleanly so percentage/status never ghost
        tft.fillRect(0, 96, SCREEN_WIDTH, SCREEN_HEIGHT - 96, TFT_BLACK);

        uint16_t border_col = 0xBDD7; // Winamp classic silver/gray
        tft.drawRect(bx, by, body_w, body_h, border_col);
        tft.drawRect(bx + 1, by + 1, body_w - 2, body_h - 2, border_col);
        tft.fillRect(bx + 2, by + 2, body_w - 4, body_h - 4, TFT_BLACK);
        tft.fillRect(bx + body_w, by + (body_h - nub_h) / 2, nub_w, nub_h, border_col);

        // Subtle bottom hint
        tft.setTextSize(1);
        tft.setTextColor(0x528A, TFT_BLACK);
        const char* hint = "Tap BOOT: Screen | Hold 3s: Exit";
        int hw = tft.textWidth(hint);
        tft.drawString(hint, (SCREEN_WIDTH - hw) / 2, 222);
    }

    if (!anim_only) {
        // Live percentage (large 3x retro font centered below battery icon)
        tft.fillRect(40, 158, 240, 52, TFT_BLACK);

        char pct_buf[8];
        int shown_pct = (is_usb_charging && is_usb_full) ? 100 : current_battery_pct;
        snprintf(pct_buf, sizeof(pct_buf), "%d%%", shown_pct);
        tft.setTextSize(3);
        int pw = tft.textWidth(pct_buf);
        uint16_t pct_col = (is_usb_charging && is_usb_full) ? 0x07E0 : 0x07FF;
        tft.setTextColor(pct_col, TFT_BLACK);
        tft.drawString(pct_buf, (SCREEN_WIDTH - pw) / 2, 160);

        // Status subtitle centered below percentage
        const char* status_str;
        uint16_t status_col;
        if (is_usb_charging && is_usb_full) {
            status_str = "CHARGED - 100% FULL";
            status_col = 0x07E0; // Neon green
        } else if (is_usb_charging) {
            status_str = "CHARGING";
            status_col = 0xFFE0; // Warm yellow
        } else {
            status_str = "PLUG USB TO CHARGE";
            status_col = WA_TEXT_ORANGE;
        }
        tft.setTextSize(1);
        int sw = tft.textWidth(status_str);
        tft.setTextColor(status_col, TFT_BLACK);
        tft.drawString(status_str, (SCREEN_WIDTH - sw) / 2, 196);
    }

    // Inner animated or proportional gauge bar (76x28 px)
    int fill_w = 0;
    uint16_t fill_col = 0x07E0;

    if (is_usb_charging && !is_usb_full) {
        static const uint8_t anim_widths[7]  = {0, 12, 25, 38, 51, 64, 76};
        static const uint16_t anim_colors[7] = {
            TFT_BLACK, 0xF800, 0xF800, // Red
            0xFFE0, 0xFFE0,            // Yellow
            0x07E0, 0x07E0             // Green
        };
        uint8_t step = bat_charge_anim_step % 7;
        fill_w = anim_widths[step];
        fill_col = anim_colors[step];
    } else if (is_usb_charging && is_usb_full) {
        fill_w = inner_w;
        fill_col = 0x07E0;
    } else {
        fill_w = (current_battery_pct * inner_w) / 100;
        fill_col = (current_battery_pct > 50) ? 0x07E0 :
                   (current_battery_pct > 20) ? 0xFFE0 :
                                                0xF800;
    }

    tft.fillRect(inner_x, inner_y, inner_w, inner_h, TFT_BLACK);
    if (fill_w > 0) {
        tft.fillRect(inner_x, inner_y, fill_w, inner_h, fill_col);
    }
}

void draw_volume_indicator(bool clear_bg) {
    int vol_pct = (current_volume * 100) / 127;
    char vol_buf[8];
    snprintf(vol_buf, sizeof(vol_buf), "%d%%", vol_pct);

    tft.setTextSize(1);
    int text_w = tft.textWidth(vol_buf);
    int text_x = 308 - text_w;
    int tri_w = 17;
    int tri_x = text_x - 4 - tri_w;

    if (clear_bg) {
        restore_bg_region(250, 223, 62, 16);
    }

    // 1. Draw 6 Ascending Triangle Signal Bars (Green -> Yellow -> Red)
    // Left-to-right ascending heights: 3, 4, 5, 6, 7, 8 px (base at y=234)
    int active_bars = (vol_pct <= 0) ? 0 : constrain((vol_pct * 6 + 45) / 100, 1, 6);

    for (int i = 0; i < 6; i++) {
        int bx = tri_x + i * 3;
        int bh = 3 + i; // Heights: 3, 4, 5, 6, 7, 8
        int by = 234 - bh;

        uint16_t bar_col = (i < 3) ? 0x07E0 :  // Green (bars 0, 1, 2)
                           (i < 5) ? 0xFFE0 :  // Yellow (bars 3, 4)
                                     0xF800;   // Red (bar 5)

        if (i < active_bars) {
            tft.fillRect(bx, by, 2, bh, bar_col);
        } else {
            tft.fillRect(bx, by, 2, bh, 0x2104); // Dimmed inactive background
            tft.drawFastVLine(bx, by, bh, 0x52AA); // Dim outline guide
        }
    }

    // 2. Active Volume Overlay Selection Box (when volume slider is open)
    if (is_vol_overlay_open) {
        int vol_total_w = 308 - tri_x;
        tft.drawRect(tri_x - 3, 224, vol_total_w + 5, 14, WA_TEXT_GREEN);
        tft.setTextColor(WA_TEXT_GREEN);
    } else {
        tft.setTextColor(0x07FF); // Cyan Blue matching BT device and battery %
    }

    // 3. Volume Percentage Text
    tft.drawString(vol_buf, text_x, 226);
}

void draw_winamp_footer(bool clear_bg, bool vol_only) {
    if (vol_only) {
        draw_volume_indicator(true);
        return;
    }

    if (clear_bg) {
        restore_bg_region(10, 223, 300, 16);
    }

    tft.setTextSize(1);

    // 1. Bluetooth icon symbol & Connected device name on bottom left (x=14, y=226)
    int bt_x = 14;
    uint16_t icon_col = is_bt_connected ? 0x07FF : 0x7BEF;
    tft.drawBitmap(bt_x, 226, bt_icon, 8, 8, icon_col);

    String bt_name = "Not Connected";
    if (is_bt_connected) {
        if (connected_bt_name.length() > 0 && connected_bt_name.indexOf(':') == -1) {
            bt_name = connected_bt_name;
        } else if (selected_bt_device < bt_devices.size() &&
                   bt_devices[selected_bt_device].name.length() > 0 &&
                   bt_devices[selected_bt_device].name.indexOf(':') == -1) {
            bt_name = bt_devices[selected_bt_device].name;
        } else {
            bt_name = "Connected";
        }
    } else if (is_scanning) {
        bt_name = "Scanning...";
    } else if (is_connecting) {
        bt_name = "Connecting...";
    }

    // Clip Bluetooth device name to prevent overlapping battery indicator in the center
    bt_name = sanitize_utf8_to_ascii(bt_name);
    int max_bt_w = 134 - (bt_x + 12) - 4;
    while (bt_name.length() > 3 && tft.textWidth(bt_name) > max_bt_w) {
        bt_name.remove(bt_name.length() - 1);
    }

    tft.setTextColor(icon_col);
    tft.drawString(bt_name, bt_x + 12, 226);

    // 2. Battery Status / Percentage in bottom center (x=160)
    draw_battery_indicator(false);

    // 3. Volume Ascending Triangle Signal & Percentage on bottom right (x=308)
    draw_volume_indicator(false);
}

void open_vol_overlay() {
    if (is_vol_overlay_open) return;
    is_vol_overlay_open = true;
    vol_overlay_last_interaction = millis();
    last_activity_time = millis();
    draw_vol_overlay(false);
    draw_winamp_footer(true, true);
}

void close_vol_overlay() {
    if (!is_vol_overlay_open) return;
    is_vol_overlay_open = false;
    restore_bg_region(114, 162, 198, 56);
    if (currentState == PLAYER) {
        draw_player_playlist_rows();
    } else {
        ui_dirty = true;
    }
    draw_winamp_footer(true, true);
}

void draw_vol_overlay(bool slider_only) {
    int ox = 114;
    int oy = 162;
    int ow = 198;
    int oh = 56;

    int track_x = 136;
    int track_y = 188;
    int track_w = 150;
    int track_h = 16;
    int knob_min_x = 138;
    int knob_max_x = 272; // track_x + track_w - THUMB_VOLUME_W - 2 = 136 + 150 - 12 - 2

    float ratio = (float)current_volume / 127.0f;
    ratio = constrain(ratio, 0.0f, 1.0f);
    int knob_x = knob_min_x + (int)(ratio * (knob_max_x - knob_min_x));
    int knob_y = track_y + (track_h - THUMB_VOLUME_H) / 2; // 188 + 3 = 191

    if (!slider_only) {
        // Outer border and panel fill (Classic Winamp style)
        tft.drawRect(ox, oy, ow, oh, 0x4208);
        tft.drawRect(ox + 1, oy + 1, ow - 2, oh - 2, 0x0000);
        tft.fillRect(ox + 2, oy + 2, ow - 4, oh - 4, 0x18C3);

        // Title "VOLUME"
        tft.setTextSize(1);
        tft.setTextColor(WA_TEXT_GREEN, 0x18C3);
        tft.drawString("VOLUME", ox + 8, oy + 6);

        // Close button [X]
        tft.drawRect(296, 166, 12, 11, 0x0000);
        tft.fillRect(297, 167, 10, 9, 0x3186);
        tft.setTextColor(WA_TEXT_WHITE, 0x3186);
        tft.drawString("X", 299, 168);

        // Step Down [-] Button
        tft.drawRect(120, 188, 13, 16, 0x0000);
        tft.fillRect(121, 189, 11, 14, 0x3186);
        tft.setTextColor(WA_TEXT_WHITE, 0x3186);
        tft.drawString("-", 124, 192);

        // Step Up [+] Button
        tft.drawRect(289, 188, 13, 16, 0x0000);
        tft.fillRect(290, 189, 11, 14, 0x3186);
        tft.setTextColor(WA_TEXT_WHITE, 0x3186);
        tft.drawString("+", 293, 192);

        // Recessed slider track frame
        tft.drawRect(track_x, track_y, track_w, track_h, 0x0000);
    }

    // Percentage Readout: "%3d%%"
    char vol_txt[12];
    snprintf(vol_txt, sizeof(vol_txt), "%3d%%", (current_volume * 100) / 127);
    tft.setTextSize(1);
    tft.setTextColor(WA_TEXT_CYAN, 0x18C3);
    tft.drawString(vol_txt, ox + 135, oy + 6);

    // Track bar fill: green level indicator on left, dark background on right
    int fill_w = (int)(ratio * (track_w - 4));
    if (fill_w > 0) {
        tft.fillRect(track_x + 2, track_y + 2, fill_w, track_h - 4, 0x03E0);
    }
    if ((track_w - 4) - fill_w > 0) {
        tft.fillRect(track_x + 2 + fill_w, track_y + 2, (track_w - 4) - fill_w, track_h - 4, 0x0862);
    }

    // Winamp volume thumb knob
    tft.setSwapBytes(true);
    tft.pushImage(knob_x, knob_y, THUMB_VOLUME_W, THUMB_VOLUME_H, thumb_volume);
}

void set_volume_from_touch_x(int tx) {
    int knob_min_x = 138;
    int knob_max_x = 272;
    float ratio = (float)(tx - knob_min_x) / (float)(knob_max_x - knob_min_x);
    ratio = constrain(ratio, 0.0f, 1.0f);
    int new_vol = (int)(ratio * 127.0f + 0.5f);
    new_vol = constrain(new_vol, 0, 127);
    if (new_vol != current_volume) {
        apply_volume(new_vol);
        draw_vol_overlay(true);
        draw_winamp_footer(true, true);
    }
}

void handle_vol_overlay_touch(int tx, int ty) {
    vol_overlay_last_interaction = millis();
    last_activity_time = millis();

    // 1. Close button [X] at (296, 166, 12, 11)
    if (tx >= 290 && tx <= 312 && ty >= 160 && ty <= 180) {
        close_vol_overlay();
        touch_ignore_until = millis() + 250;
        return;
    }

    // 2. Minus button [-] at (120, 188, 13, 16)
    if (tx >= 114 && tx <= 135 && ty >= 182 && ty <= 212) {
        int new_vol = current_volume - 4;
        if (new_vol < 0) new_vol = 0;
        if (new_vol != current_volume) {
            apply_volume(new_vol);
            draw_vol_overlay(true);
            draw_winamp_footer(true, true);
        }
        touch_ignore_until = millis() + 150;
        return;
    }

    // 3. Plus button [+] at (289, 188, 13, 16)
    if (tx >= 287 && tx <= 310 && ty >= 182 && ty <= 212) {
        int new_vol = current_volume + 4;
        if (new_vol > 127) new_vol = 127;
        if (new_vol != current_volume) {
            apply_volume(new_vol);
            draw_vol_overlay(true);
            draw_winamp_footer(true, true);
        }
        touch_ignore_until = millis() + 150;
        return;
    }

    // 4. Slider track (136..286, 180..216)
    if (tx >= 136 && tx <= 286 && ty >= 180 && ty <= 216) {
        set_volume_from_touch_x(tx);
        touch_ignore_until = millis() + 80;
        return;
    }

    // 5. Footer VOL tap: toggle/close
    if (ty >= 218 && tx >= 200) {
        close_vol_overlay();
        touch_ignore_until = millis() + 300;
        return;
    }

    // 6. Anywhere inside the rest of the overlay box: consume touch without closing
    if (tx >= 114 && tx <= 312 && ty >= 162 && ty <= 218) {
        return;
    }

    // 7. Anywhere outside overlay: close overlay
    close_vol_overlay();
    touch_ignore_until = millis() + 250;
}

String get_song_artist_name(const String& path) {
    String rel = path;
    String prefix = String(MUSIC_ROOT_DIR) + "/";
    if (rel.startsWith(prefix)) {
        rel = rel.substring(strlen(MUSIC_ROOT_DIR)); // retains leading '/'
    }
    if (rel.startsWith("/")) {
        int slash2 = rel.indexOf('/', 1);
        if (slash2 != -1) {
            return rel.substring(1, slash2);
        }
    }
    return "";
}

String get_song_album_name(const String& path) {
    String rel = path;
    String prefix = String(MUSIC_ROOT_DIR) + "/";
    if (rel.startsWith(prefix)) {
        rel = rel.substring(strlen(MUSIC_ROOT_DIR)); // retains leading '/'
    }
    int last_slash = rel.lastIndexOf('/');
    if (last_slash > 0) {
        int prev_slash = rel.lastIndexOf('/', last_slash - 1);
        if (prev_slash > 0) {
            return rel.substring(prev_slash + 1, last_slash);
        }
    }
    return "";
}

String get_song_title(const String& path) {
    String sname = path;
    int slash = sname.lastIndexOf('/');
    if (slash != -1) sname = sname.substring(slash + 1);
    sname.replace(".mp3", "");
    sname.replace(".wav", "");
    return sname;
}

String get_current_artist_name() {
    if (!active_playlist_files.empty() && active_song_index < active_playlist_files.size() && (is_playing || paused_song_position > 0)) {
        String artist = get_song_artist_name(active_playlist_files[active_song_index].path);
        if (artist.length() > 0) return artist;
    }
    if (!current_playlist_files.empty() && selected_song_in_player < current_playlist_files.size()) {
        String artist = get_song_artist_name(current_playlist_files[selected_song_in_player].path);
        if (artist.length() > 0) return artist;
    }
    if (viewed_artist_name.length() > 0 && !viewed_artist_name.equalsIgnoreCase(FAVOURITES_ARTIST_LABEL)) {
        return viewed_artist_name;
    }
    return "";
}

String get_current_album_name() {
    if (!active_playlist_files.empty() && active_song_index < active_playlist_files.size() && (is_playing || paused_song_position > 0)) {
        String album = get_song_album_name(active_playlist_files[active_song_index].path);
        if (album.length() > 0) return album;
    }
    if (!current_playlist_files.empty() && selected_song_in_player < current_playlist_files.size()) {
        String album = get_song_album_name(current_playlist_files[selected_song_in_player].path);
        if (album.length() > 0) return album;
    }
    if (viewed_album_name.length() > 0) {
        return viewed_album_name;
    }
    return "";
}

int get_active_player_song_index() {
    if (current_playlist_files.empty()) return -1;
    if (selected_song_in_player >= 0 && selected_song_in_player < (int)current_playlist_files.size()) {
        return selected_song_in_player;
    }
    return 0;
}

static uint32_t hash_path_ci(const String& path) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < path.length(); i++) {
        uint8_t c = (uint8_t)tolower((unsigned char)path[i]);
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static String normalize_music_path(String line) {
    line.trim();
    if (line.length() == 0 || line.startsWith("#")) return "";
    String lowerLine = line;
    lowerLine.toLowerCase();
    String lowerPrefix = String(MUSIC_ROOT_DIR) + "/";
    lowerPrefix.toLowerCase();
    if (!lowerLine.startsWith(lowerPrefix)) {
        if (line.startsWith("/")) {
            line = String(MUSIC_ROOT_DIR) + line;
        } else {
            line = String(MUSIC_ROOT_DIR) + "/" + line;
        }
    }
    return line;
}

static inline Song make_song_from_path(const String& line) {
    String lower = line;
    lower.toLowerCase();
    return {line, lower.endsWith(".wav") ? WAV : MP3};
}

void fav_cache_preload_window(int start_idx) {
    int total = (int)cached_fav_offsets.size();
    if (total <= 0) {
        fav_cache.window_start = -1;
        fav_cache.window_count = 0;
        return;
    }
    if (start_idx < 0) start_idx = 0;
    if (start_idx >= total) start_idx = total - 1;

    int expected = std::min(FAV_WINDOW_SIZE, total - start_idx);
    if (fav_cache.window_start == start_idx && fav_cache.window_count == expected) {
        return; // Already cached in RAM -> zero SD reads
    }

    sd_browsing_active = true;
    if (audio_mutex != NULL) {
        if (xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS) != pdTRUE) {
            sd_browsing_active = false;
            return;
        }
    }
    File f = SD.open(FAVOURITES_FILE, FILE_READ);
    int loaded = 0;
    if (f) {
        for (int i = 0; i < expected; i++) {
            uint32_t off = cached_fav_offsets[start_idx + i];
            if (f.seek(off)) {
                String line = normalize_music_path(f.readStringUntil('\n'));
                fav_cache.window[i] = make_song_from_path(line);
                loaded++;
            } else {
                fav_cache.window[i] = fav_cache.empty_slot;
                loaded++;
            }
        }
        f.close();
    }
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
    sd_browsing_active = false;

    if (loaded > 0) {
        fav_cache.window_start = start_idx;
        fav_cache.window_count = loaded;
    }
}

const Song& get_favourite_song(int idx, bool is_active_role) {
    int total = (int)cached_fav_offsets.size();
    if (idx < 0 || idx >= total) return fav_cache.empty_slot;

    // 1. Check dedicated pinned slot for this role first (zero SD reads)
    if (is_active_role && fav_cache.active_idx == idx) {
        return fav_cache.active_slot;
    }
    if (!is_active_role && fav_cache.viewed_idx == idx) {
        return fav_cache.viewed_slot;
    }

    // 2. Check the 5-row UI window cache (zero SD reads)
    if (fav_cache.window_start >= 0 &&
        idx >= fav_cache.window_start &&
        idx < fav_cache.window_start + fav_cache.window_count) {
        const Song& hit = fav_cache.window[idx - fav_cache.window_start];
        if (is_active_role) {
            fav_cache.active_slot = hit;
            fav_cache.active_idx = idx;
            return fav_cache.active_slot;
        }
        return hit;
    }

    // 3. Cross-check the other role's pinned slot (zero SD reads)
    if (is_active_role && fav_cache.viewed_idx == idx) {
        fav_cache.active_slot = fav_cache.viewed_slot;
        fav_cache.active_idx = idx;
        return fav_cache.active_slot;
    }
    if (!is_active_role && fav_cache.active_idx == idx) {
        return fav_cache.active_slot;
    }

    // 4. Cache miss: read single line (~60 bytes) from /data/favourites.txt at exact byte offset
    Song loaded = fav_cache.empty_slot;
    sd_browsing_active = true;
    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    File f = SD.open(FAVOURITES_FILE, FILE_READ);
    if (f) {
        if (f.seek(cached_fav_offsets[idx])) {
            String line = normalize_music_path(f.readStringUntil('\n'));
            if (line.length() > 0) {
                loaded = make_song_from_path(line);
            }
        }
        f.close();
    }
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
    sd_browsing_active = false;

    if (is_active_role) {
        fav_cache.active_slot = loaded;
        fav_cache.active_idx = idx;
        return fav_cache.active_slot;
    } else {
        fav_cache.viewed_slot = loaded;
        fav_cache.viewed_idx = idx;
        return fav_cache.viewed_slot;
    }
}

void load_favourites_cache(bool force_reload) {
    if (!cached_fav_hashes.empty() && !force_reload) return;
    cached_fav_hashes.clear();
    cached_fav_offsets.clear();
    fav_cache.invalidate();

    bool exists = false;
    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    exists = SD.exists(FAVOURITES_FILE);
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
    if (!exists) return;

    if (audio_mutex != NULL) {
        xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    }
    File f = SD.open(FAVOURITES_FILE, FILE_READ);
    if (f) {
        while (f.available()) {
            uint32_t line_off = (uint32_t)f.position();
            String line = normalize_music_path(f.readStringUntil('\n'));
            if (line.length() > 0) {
                cached_fav_hashes.push_back(hash_path_ci(line));
                cached_fav_offsets.push_back(line_off);
            }
            if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
            vTaskDelay(1 / portTICK_PERIOD_MS);
            if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
        }
        f.close();
    }
    if (audio_mutex != NULL) {
        xSemaphoreGive(audio_mutex);
    }
    cached_fav_hashes.shrink_to_fit();
    cached_fav_offsets.shrink_to_fit();
    Serial.printf("[Favourites] Indexed %d tracks (%u bytes RAM: hashes + offsets)\n",
                  cached_fav_hashes.size(),
                  (unsigned)((cached_fav_hashes.size() + cached_fav_offsets.size()) * sizeof(uint32_t)));
}

bool is_song_in_favourites(const String& song_path) {
    if (song_path.length() == 0) return false;
    uint32_t h = hash_path_ci(song_path);
    for (uint32_t entry : cached_fav_hashes) {
        if (entry == h) return true;
    }
    return false;
}

bool toggle_song_favourite(const String& song_path) {
    if (song_path.length() == 0) return false;

    bool currently_fav = is_song_in_favourites(song_path);

    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 100 / portTICK_PERIOD_MS);
    if (!SD.exists(DATA_ROOT_DIR)) {
        SD.mkdir(DATA_ROOT_DIR);
    }

    if (!currently_fav) {
        // Fast O(1) RAM append directly to /data/favourites.txt
        bool need_leading_nl = false;
        uint32_t prev_size = 0;
        if (SD.exists(FAVOURITES_FILE)) {
            File rf = SD.open(FAVOURITES_FILE, FILE_READ);
            if (rf) {
                prev_size = (uint32_t)rf.size();
                if (prev_size > 0 && rf.seek(prev_size - 1)) {
                    int last_ch = rf.read();
                    if (last_ch != '\n') need_leading_nl = true;
                }
                rf.close();
            }
        }
        File wf = SD.open(FAVOURITES_FILE, FILE_APPEND);
        if (wf) {
            if (need_leading_nl) wf.write('\n');
            uint32_t new_off = prev_size + (need_leading_nl ? 1u : 0u);
            wf.println(song_path);
            wf.close();
            cached_fav_hashes.push_back(hash_path_ci(song_path));
            cached_fav_offsets.push_back(new_off);
            Serial.printf("[Favourites] Added (%d total): %s\n",
                          (int)cached_fav_offsets.size(), song_path.c_str());
        }
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);

        fav_cache.invalidate();
        if (active_playlist_files.is_fav_backed() && is_shuffle_enabled) {
            init_shuffle_order(active_song_index);
        }
        return true;
    } else {
        // Streaming O(1) RAM removal: copy kept lines to /data/favourites.tmp and swap
        const char* TMP_FAV_FILE = "/data/favourites.tmp";
        std::vector<uint32_t> new_hashes;
        std::vector<uint32_t> new_offsets;
        if (cached_fav_offsets.size() > 1) {
            new_hashes.reserve(cached_fav_offsets.size() - 1);
            new_offsets.reserve(cached_fav_offsets.size() - 1);
        }

        int removed_idx = -1;
        int cur_idx = 0;
        bool write_ok = false;

        if (SD.exists(FAVOURITES_FILE)) {
            File rf = SD.open(FAVOURITES_FILE, FILE_READ);
            File wf = SD.open(TMP_FAV_FILE, FILE_WRITE);
            if (rf && wf) {
                while (rf.available()) {
                    String line = normalize_music_path(rf.readStringUntil('\n'));
                    if (line.length() > 0) {
                        if (line.equalsIgnoreCase(song_path)) {
                            if (removed_idx < 0) removed_idx = cur_idx;
                        } else {
                            uint32_t off = (uint32_t)wf.position();
                            wf.println(line);
                            new_hashes.push_back(hash_path_ci(line));
                            new_offsets.push_back(off);
                        }
                        cur_idx++;
                    }
                }
                write_ok = true;
            }
            if (rf) rf.close();
            if (wf) wf.close();

            if (write_ok) {
                SD.remove(FAVOURITES_FILE);
                SD.rename(TMP_FAV_FILE, FAVOURITES_FILE);
                cached_fav_hashes.swap(new_hashes);
                cached_fav_offsets.swap(new_offsets);
                cached_fav_hashes.shrink_to_fit();
                cached_fav_offsets.shrink_to_fit();
                Serial.printf("[Favourites] Removed (%d total): %s\n",
                              (int)cached_fav_offsets.size(), song_path.c_str());
            } else if (SD.exists(TMP_FAV_FILE)) {
                SD.remove(TMP_FAV_FILE);
            }
        }
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);

        fav_cache.invalidate();

        int new_total = (int)cached_fav_offsets.size();
        if (active_playlist_files.is_fav_backed()) {
            if (new_total == 0) {
                active_song_index = 0;
            } else {
                if (removed_idx >= 0 && removed_idx < active_song_index) {
                    active_song_index--;
                }
                if (active_song_index >= new_total) {
                    active_song_index = new_total - 1;
                }
            }
            if (is_shuffle_enabled) {
                init_shuffle_order(new_total > 0 ? active_song_index : -1);
            }
        }
        if (current_playlist_files.is_fav_backed()) {
            if (new_total == 0) {
                selected_song_in_player = 0;
                player_scroll_offset = 0;
            } else {
                if (selected_song_in_player >= new_total) {
                    selected_song_in_player = new_total - 1;
                }
                if (player_scroll_offset > std::max(0, new_total - 5)) {
                    player_scroll_offset = std::max(0, new_total - 5);
                }
            }
        }
        return false;
    }
}

void load_and_play_favourites() {
    load_favourites_cache();

    // Instant zero-RAM-duplication bind to /data/favourites.txt offset index
    current_playlist_files.use_favourites();
    viewed_playlist_path = "FAVOURITES";
    viewed_artist_name = "Favourites";
    viewed_album_name = "Favourites";

    if (!current_playlist_files.empty()) {
        currentState = PLAYER;
        ui_dirty = true;
        touch_ignore_until = millis() + 500;

        if (is_playing || (paused_song_position > 0 && !playback_stopped_by_user)) {
            if (is_viewing_active_playlist()) {
                selected_song_in_player = active_song_index;
                calculate_scroll_offset(selected_song_in_player, current_playlist_files.size(), player_scroll_offset, 5);
            } else {
                selected_song_in_player = 0;
                player_scroll_offset = 0;
            }
            fav_cache_preload_window(player_scroll_offset);
            Serial.printf("[Favourites] Bound %d favourite tracks via file-offset index (playback active, continuing)\n",
                          (int)current_playlist_files.size());
        } else {
            active_playlist_files = current_playlist_files; // O(1), zero path string copies
            active_playlist_path = "FAVOURITES";

            // Favourites playlist defaults to SHUFFLE mode
            is_shuffle_enabled = true;
            init_shuffle_order(-1); // Pick a truly random starting track across all favourites
            active_song_index = (!shuffle_order.empty()) ? shuffle_order[0] : 0;
            selected_song_in_player = active_song_index;
            calculate_scroll_offset(selected_song_in_player, active_playlist_files.size(), player_scroll_offset, 5);
            paused_song_position = 0;
            playback_stopped_by_user = false;

            fav_cache_preload_window(player_scroll_offset);
            const Song& start_song = active_playlist_files[active_song_index];
            current_song_is_favourite = is_song_in_favourites(start_song.path);
            play_song(start_song, 0);
            Serial.printf("[Favourites] Started %d favourite tracks in SHUFFLE mode via file-offset index (track %d: %s)\n",
                          (int)active_playlist_files.size(), active_song_index + 1, start_song.path.c_str());
        }
    } else {
        if (!is_playing) {
            stop_playback();
            active_song_index = 0;
            paused_song_position = 0;
        }
        selected_song_in_player = 0;
        player_scroll_offset = 0;
        currentState = PLAYER;
        ui_dirty = true;
        touch_ignore_until = millis() + 500;
        Serial.println("[Favourites] Favourites list is empty");
    }
}

void render_winamp_player() {
    last_drawn_seeker_x = -1;
    tft.setSwapBytes(true);
    tft.pushImage(0, 0, 320, 240, winamp_bg_player);

    const Song* active_or_viewed_song = nullptr;
    int disp_track_idx = 0;
    if (!active_playlist_files.empty() && active_song_index < active_playlist_files.size() && (is_playing || paused_song_position > 0)) {
        active_or_viewed_song = &active_playlist_files[active_song_index];
        disp_track_idx = active_song_index;
    } else if (!current_playlist_files.empty() && selected_song_in_player < current_playlist_files.size()) {
        active_or_viewed_song = &current_playlist_files[selected_song_in_player];
        disp_track_idx = selected_song_in_player;
    }

    String fmt = (active_or_viewed_song != nullptr && active_or_viewed_song->type == WAV) ? "WAV" : "MP3";
    tft.setTextColor(WA_TEXT_GREEN, TFT_BLACK);
    tft.setTextSize(1);
    char spec_buf[32];
    int sr = diag_sample_rate > 0 ? (diag_sample_rate / 1000) : 44;
    int br = diag_bitrate > 0 ? (diag_bitrate / 1000) : 128;
    snprintf(spec_buf, sizeof(spec_buf), "%d kbps %d kHz %s", br, sr, fmt.c_str());
    tft.drawString(spec_buf, 92, 54);

    // Favourite Star Button on the right of quality & format text (reflects currently viewed/selected song)
    int active_idx = get_active_player_song_index();
    if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
        current_song_is_favourite = is_song_in_favourites(current_playlist_files[active_idx].path);
    } else {
        current_song_is_favourite = false;
    }
    draw_player_fav_button(current_song_is_favourite);

    if (active_or_viewed_song != nullptr) {
        String sname = get_song_title(active_or_viewed_song->path);
        String artist = get_current_artist_name();
        String marquee_str = String(disp_track_idx + 1) + ". " + (artist.length() > 0 ? artist + " - " : "") + sname;
        // Box 1 (y: 19..34): Song title only, vertically centered at y=23
        draw_dynamic_text(marquee_str, 23, 92, 218, true, 1, WA_TEXT_GREEN, TFT_BLACK);

        // Box 2 (y: 38..65): Album name above quality/format (y=54) and FAV button (y=51..64)
        String album_name = get_current_album_name();
        if (album_name.length() > 0) {
            draw_dynamic_text(album_name, 40, 92, 218, true, 0, WA_TEXT_GREEN, TFT_BLACK);
        } else {
            tft.fillRect(92, 40, 218, 8, TFT_BLACK);
        }
    }

    draw_player_transport_buttons();
    draw_winamp_time(song_elapsed_seconds, true);
    draw_spectrum_analyzer(true);
    draw_progress_seeker(true);
    draw_player_playlist_rows();
    draw_winamp_footer();
}

void draw_winamp_titlebar(const char* title) {
    if (!title || strlen(title) == 0) return;
    tft.setTextSize(1);
    String display_title = sanitize_utf8_to_ascii(String(title));
    int tw = tft.textWidth(display_title);
    int max_tw = 250;
    if (tw > max_tw) {
        while (display_title.length() > 3 && tft.textWidth(display_title + "...") > max_tw) {
            display_title.remove(display_title.length() - 1);
        }
        display_title += "...";
        tw = tft.textWidth(display_title);
    }
    
    int tx = (SCREEN_WIDTH - tw) / 2;
    int pad = 5;
    int x0 = tx - pad;
    int x1 = tx + tw + pad;
    if (x0 < 25) x0 = 25;
    if (x1 > 298) x1 = 298;
    
    // Winamp titlebar plate colors (RGB565)
    uint16_t plate_bg = 0x2968;
    uint16_t rib_hi   = 0x73EE;
    uint16_t rib_lo   = 0x18E4;

    tft.fillRect(x0, 2, (x1 - x0 + 1), 12, plate_bg);
    tft.drawFastHLine(x0, 2, (x1 - x0 + 1), rib_hi);
    tft.drawFastHLine(x0, 13, (x1 - x0 + 1), rib_hi);
    tft.drawFastVLine(x0, 2, 12, rib_lo);
    tft.drawFastVLine(x1, 2, 12, rib_hi);

    // Subtle shadow + silver/white text
    tft.setTextColor(0x18C3, plate_bg);
    tft.drawString(display_title, tx + 1, 5);
    tft.setTextColor(0xFFFF, plate_bg);
    tft.drawString(display_title, tx, 4);
}

void render_winamp_list(const char* title, const std::vector<String>& items, int selected, int scroll_offset, bool show_back_btn) {
    for (int k = 1; k <= 8; k++) {
        is_marquee_active[k] = false;
    }

    tft.setSwapBytes(true);
    tft.pushImage(0, 0, 320, 240, winamp_bg_list);

    draw_winamp_titlebar(title);

    int total = items.size();
    for (int i = 0; i < 8; i++) {
        int idx = scroll_offset + i;
        if (idx >= total) break;
        int y_pos = 19 + i * 22;
        bool is_sel = (idx == selected);

        uint16_t row_bg = is_sel ? WA_SELECT_BLUE : TFT_BLACK;
        uint16_t text_col = is_sel ? WA_TEXT_WHITE : WA_TEXT_GREEN;

        tft.fillRect(8, y_pos, 304, 20, row_bg);
        if (is_sel) {
            tft.drawRect(8, y_pos, 304, 20, WA_SELECT_LINE);
        }

        bool is_saved_device = (currentState == BT_DISCOVERY && idx < bt_devices.size() && bt_devices[idx].is_saved);

        String name = items[idx];
        int max_text_w = (currentState == BT_DISCOVERY) ? 265 : 280;
        draw_dynamic_text((is_sel ? "> " : "  ") + name, y_pos + 4, 14, max_text_w, is_sel, i + 1, text_col, row_bg);

        if (currentState == BT_DISCOVERY && idx < bt_devices.size()) {
            bool is_detected = bt_devices[idx].is_detected;
            if (is_bt_connected && memcmp(bt_devices[idx].address, target_bt_address, ESP_BD_ADDR_LEN) == 0) {
                is_detected = true;
            } else if (bt_devices[idx].last_seen > 0 && (millis() - bt_devices[idx].last_seen < 25000)) {
                is_detected = true;
            } else {
                is_detected = false;
            }

            uint16_t bt_color = is_detected ? 0xFFE0 : 0x7BEF; // Yellow if detected, Grey if not detected
            tft.drawBitmap(284, y_pos + 6, bt_icon, 8, 8, bt_color);

            if (is_saved_device) {
                tft.drawBitmap(296, y_pos + 6, star_icon, 8, 8, 0xFFE0);
            }
        }
    }

    if (total == 0) {
        tft.setTextColor(WA_TEXT_CYAN, TFT_BLACK);
        tft.drawString((currentState == BT_DISCOVERY) ? "Scanning for devices..." : "No items found.", 30, 80);
    }

    if (currentState == BT_DISCOVERY) {
        bool sel_is_saved = (!bt_devices.empty() && selected < bt_devices.size() && bt_devices[selected].is_saved);
        bool confirming = (delete_confirm_pending && (millis() < delete_confirm_until) && (selected == delete_confirm_target_index));

        draw_touch_button(4, 200, 58, 24, "^ UP");
        draw_touch_button(66, 200, 62, 24, "CONNECT");
        draw_touch_button(132, 200, 58, 24, "v DOWN");
        if (confirming) {
            draw_touch_button(194, 200, 58, 24, "SURE?", true, false);
        } else if (sel_is_saved) {
            draw_touch_button(194, 200, 58, 24, "DELETE", false, false);
        } else {
            draw_touch_button(194, 200, 58, 24, "DELETE", false, true); // disabled
        }
        draw_touch_button(256, 200, 60, 24, "RESCAN");
    } else if (currentState == ARTIST_SELECTION) {
        draw_touch_button(6, 200, 100, 24, "^ UP");
        draw_touch_button(110, 200, 100, 24, "SELECT");
        draw_touch_button(214, 200, 100, 24, "v DOWN");
    } else {
        draw_touch_button(6, 200, 76, 24, "^ UP");
        draw_touch_button(83, 200, 76, 24, "SELECT");
        draw_touch_button(160, 200, 76, 24, "v DOWN");
        draw_touch_button(237, 200, 76, 24, "<- BACK");
    }

    draw_winamp_footer();
}

void update_winamp_list_marquee() {
    if (!is_display_on || is_vol_overlay_open) return;

    const String* selected_name = nullptr;
    int selected = -1;
    int scroll_offset = 0;
    int max_text_w = 280;

    if (currentState == ARTIST_SELECTION) {
        selected = selected_artist;
        scroll_offset = artist_scroll_offset;
        if (selected >= 0 && selected < (int)artists.size()) {
            selected_name = &artists[selected];
        }
    } else if (currentState == PLAYLIST_SELECTION) {
        selected = selected_playlist;
        scroll_offset = playlist_scroll_offset;
        if (selected >= 0 && selected < (int)playlists.size()) {
            selected_name = &playlists[selected];
        }
    } else if (currentState == BT_DISCOVERY) {
        selected = selected_bt_device;
        scroll_offset = bt_discovery_scroll_offset;
        max_text_w = 265;
        if (selected >= 0 && selected < (int)bt_devices.size()) {
            selected_name = &bt_devices[selected].name;
        }
    } else {
        return;
    }

    if (!selected_name) return;

    int visible_row = selected - scroll_offset;
    if (visible_row < 0 || visible_row >= 8) return;

    int line_index = visible_row + 1;
    if (!is_marquee_active[line_index]) return;

    int y_pos = 19 + visible_row * 22;
    draw_dynamic_text("> " + *selected_name, y_pos + 4, 14, max_text_w, true, line_index, WA_TEXT_WHITE, WA_SELECT_BLUE);
}

void render_winamp_connecting() {
    tft.setSwapBytes(true);
    tft.pushImage(0, 0, 320, 240, winamp_bg_list);

    draw_winamp_titlebar("CONNECTING");

    tft.fillRoundRect(30, 60, 260, 100, 4, 0x10A2);
    tft.drawRoundRect(30, 60, 260, 100, 4, 0x7BEF);
    tft.drawRoundRect(31, 61, 258, 98, 3, 0x3186);

    tft.setTextColor(WA_TEXT_GREEN, 0x10A2);
    tft.drawString("Connecting to Speaker...", 50, 80);

    String name = (connected_bt_name.length() > 0 && connected_bt_name.indexOf(':') == -1) ? connected_bt_name :
                  ((selected_bt_device < bt_devices.size() && bt_devices[selected_bt_device].name.indexOf(':') == -1)
                   ? bt_devices[selected_bt_device].name : "Bluetooth Speaker");
    tft.setTextColor(WA_TEXT_CYAN, 0x10A2);
    tft.drawString(name, 50, 105);

    tft.setTextColor(WA_TEXT_ORANGE, 0x10A2);
    tft.drawString("Please wait...", 50, 130);

    draw_winamp_footer();
}

// =========================================================================
// MicroSD Splash Screen Display
// =========================================================================
static uint16_t read16_le(File &f) {
    uint16_t val = 0;
    f.read((uint8_t*)&val, 2);
    return val;
}

static uint32_t read32_le(File &f) {
    uint32_t val = 0;
    f.read((uint8_t*)&val, 4);
    return val;
}

bool display_bmp_image(const char* filepath, int y_override) {
    File f = SD.open(filepath, FILE_READ);
    if (!f) return false;

    if (read16_le(f) != 0x4D42) { // Signature 'BM'
        f.close();
        return false;
    }

    read32_le(f); // file size
    read32_le(f); // reserved
    uint32_t data_offset = read32_le(f);
    read32_le(f); // DIB header size
    int32_t w = (int32_t)read32_le(f);
    int32_t h = (int32_t)read32_le(f);
    uint16_t planes = read16_le(f);
    uint16_t bpp = read16_le(f);
    uint32_t compression = read32_le(f);

    if (w <= 0 || h == 0 || planes != 1 || (compression != 0 && compression != 3)) {
        Serial.printf("[Splash] Unsupported BMP header in %s (w=%d, h=%d, bpp=%d, comp=%d)\n",
                      filepath, w, h, bpp, compression);
        f.close();
        return false;
    }

    if (bpp != 24 && bpp != 32 && bpp != 16) {
        Serial.printf("[Splash] Unsupported BMP bit depth %d bpp in %s\n", bpp, filepath);
        f.close();
        return false;
    }

    bool flip = (h > 0);
    uint16_t img_h = (h > 0) ? h : -h;
    uint16_t img_w = (uint16_t)w;

    uint32_t bytes_per_pixel = (bpp + 7) / 8;
    uint32_t row_stride = ((img_w * bytes_per_pixel + 3) & ~3);

    // Limit maximum scanline to 16KB to prevent excessive heap allocation on extreme resolutions
    if (row_stride > 16384) {
        Serial.printf("[Splash] BMP scanline too large: %u bytes (>16KB)\n", row_stride);
        f.close();
        return false;
    }

    uint8_t* raw_line = (uint8_t*)malloc(row_stride);
    if (!raw_line) {
        Serial.printf("[Splash] Out of memory allocating scanline buffer (%u bytes, free heap: %u)\n",
                      row_stride, ESP.getFreeHeap());
        f.close();
        return false;
    }

    uint16_t* rgb_line = (uint16_t*)malloc(320 * sizeof(uint16_t));
    if (!rgb_line) {
        free(raw_line);
        f.close();
        return false;
    }

    // Native 1:1 pixel rendering (no resizing / no scaling)
    int16_t draw_w = (img_w > 320) ? 320 : img_w;
    int16_t draw_h = (img_h > 240) ? 240 : img_h;
    int16_t start_x = (320 - draw_w) / 2;
    int16_t start_y = (y_override >= 0 && (y_override + draw_h) <= 240) ? (int16_t)y_override : (240 - draw_h) / 2;
    uint16_t src_start_x = (img_w > 320) ? ((img_w - 320) / 2) : 0;
    uint16_t src_start_y = (img_h > 240) ? ((img_h - 240) / 2) : 0;

    Serial.printf("[Splash] Rendering BMP %s (%dx%d, 1:1 native at [%d, %d], %d bpp)...\n",
                  filepath, img_w, img_h, start_x, start_y, bpp);
    unsigned long start_load = millis();

    bool oldSwap = tft.getSwapBytes();
    tft.setSwapBytes(true);

    if (draw_w < 320 || draw_h < 240) {
        tft.fillScreen(TFT_BLACK);
    }

    bool is_sequential = (flip && (img_w == draw_w) && (img_h == draw_h));
    if (is_sequential) {
        // Fast sequential 1:1 stream (zero seeks)
        f.seek(data_offset);
        for (uint16_t i = 0; i < draw_h; i++) {
            if ((i & 31) == 0) esp_task_wdt_reset();
            int bytes_read = f.read(raw_line, row_stride);
            if (bytes_read <= 0) break;

            if (bpp == 24) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    uint8_t b = raw_line[col * 3];
                    uint8_t g = raw_line[col * 3 + 1];
                    uint8_t r = raw_line[col * 3 + 2];
                    rgb_line[col] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                }
            } else if (bpp == 32) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    uint8_t b = raw_line[col * 4];
                    uint8_t g = raw_line[col * 4 + 1];
                    uint8_t r = raw_line[col * 4 + 2];
                    rgb_line[col] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                }
            } else if (bpp == 16) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    rgb_line[col] = raw_line[col * 2] | (raw_line[col * 2 + 1] << 8);
                }
            }
            tft.pushImage(start_x, start_y + (draw_h - 1 - i), draw_w, 1, rgb_line);
        }
    } else {
        // 1:1 centered window for oversized images (no resizing)
        for (uint16_t line = 0; line < draw_h; line++) {
            if ((line & 31) == 0) esp_task_wdt_reset();

            uint32_t src_y = src_start_y + line;
            uint32_t file_row = flip ? ((img_h - 1) - src_y) : src_y;
            f.seek(data_offset + file_row * row_stride);

            int bytes_read = f.read(raw_line, row_stride);
            if (bytes_read <= 0) break;

            if (bpp == 24) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    uint32_t px = (uint32_t)(src_start_x + col) * 3;
                    uint8_t b = raw_line[px];
                    uint8_t g = raw_line[px + 1];
                    uint8_t r = raw_line[px + 2];
                    rgb_line[col] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                }
            } else if (bpp == 32) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    uint32_t px = (uint32_t)(src_start_x + col) * 4;
                    uint8_t b = raw_line[px];
                    uint8_t g = raw_line[px + 1];
                    uint8_t r = raw_line[px + 2];
                    rgb_line[col] = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
                }
            } else if (bpp == 16) {
                for (uint16_t col = 0; col < draw_w; col++) {
                    uint32_t px = (uint32_t)(src_start_x + col) * 2;
                    rgb_line[col] = raw_line[px] | (raw_line[px + 1] << 8);
                }
            }
            tft.pushImage(start_x, start_y + line, draw_w, 1, rgb_line);
        }
    }

    tft.setSwapBytes(oldSwap);
    free(rgb_line);
    free(raw_line);
    f.close();
    Serial.printf("[Splash] Image rendered in %lu ms\n", millis() - start_load);
    return true;
}

bool display_raw_image(const char* filepath) {
    File f = SD.open(filepath, FILE_READ);
    if (!f) return false;
    if (f.size() != (320 * 240 * 2)) {
        f.close();
        return false;
    }

    Serial.printf("[Splash] Rendering RAW RGB565 image %s...\n", filepath);
    unsigned long start_load = millis();
    uint16_t* rgb_line = (uint16_t*)malloc(320 * sizeof(uint16_t));
    if (!rgb_line) {
        f.close();
        return false;
    }

    bool oldSwap = tft.getSwapBytes();
    tft.setSwapBytes(true);

    for (int y = 0; y < 240; y++) {
        f.read((uint8_t*)rgb_line, 640);
        tft.pushImage(0, y, 320, 1, rgb_line);
    }

    tft.setSwapBytes(oldSwap);
    free(rgb_line);
    f.close();
    Serial.printf("[Splash] RAW image rendered in %lu ms\n", millis() - start_load);
    return true;
}

void check_and_show_splash_screen() {
    const char* candidates[] = {
        "/data/splash.bmp",
        "/data/boot.bmp",
        "/data/splash.bin",
        "/data/splash.raw"
    };

    bool splash_shown = false;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (!SD.exists(candidates[i])) continue;

        String path = candidates[i];
        if (path.endsWith(".bmp")) {
            splash_shown = display_bmp_image(candidates[i]);
        } else if (path.endsWith(".bin") || path.endsWith(".raw")) {
            splash_shown = display_raw_image(candidates[i]);
        }

        if (splash_shown) {
            Serial.printf("[Splash] Displaying %s (preloading /mp3 index in background)...\n", candidates[i]);
            unsigned long splash_start = millis();
            pinMode(BTN_BOOT, INPUT_PULLUP); // BOOT button

            // Preload all /mp3 artists & albums into compact RAM pool while splash is visible
            preload_music_library();

            while (millis() - splash_start < 5000) {
                esp_task_wdt_reset();
                int tx = 0, ty = 0;
                if (touch.getTouch(tx, ty) || digitalRead(BTN_BOOT) == LOW) {
                    Serial.println("[Splash] Early dismiss triggered by user touch or BOOT button.");
                    while (touch.getTouch(tx, ty) || digitalRead(BTN_BOOT) == LOW) {
                        esp_task_wdt_reset();
                        delay(20);
                    }
                    delay(50);
                    break;
                }
                delay(30);
            }
            break;
        }
    }

    if (!splash_shown) {
        Serial.println("[Splash] No splash image found in /data. Preloading /mp3 index...");
        preload_music_library();
    }
}

// =========================================================================
// Setup & Initialization
// =========================================================================
void setup() {
    // Run CPU at full 240MHz to provide required compute headroom for simultaneous
    // Helix MP3 software decoding, real-time Bluetooth A2DP SBC encoding, and SD SPI reads
    setCpuFrequencyMhz(240);

    delay(1000);
    Serial.begin(115200);
    while (!Serial && millis() < 2000) delay(10);
    Serial.println("\n==========================================");
    Serial.println("  ESP32-2432S028 (CYD) Winamp Player Starting");
    Serial.println("==========================================");
    Serial.printf("[Power] CPU Frequency: %d MHz\n", getCpuFrequencyMhz());

    // Reconfigure Task Watchdog Timer to 15s with non-panic warning to prevent resets during SD operations
    esp_task_wdt_init(15, false);

    // 0. Initialize Onboard RGB LED (Active-LOW: duty 255 = OFF; Red/Green PWM used for USB charging glow)
    ledcSetup(LED_RED_PWM_CHANNEL, LCD_BL_PWM_FREQ, LCD_BL_PWM_RES);
    ledcAttachPin(LED_RED, LED_RED_PWM_CHANNEL);
    ledcSetup(LED_GREEN_PWM_CHANNEL, LCD_BL_PWM_FREQ, LCD_BL_PWM_RES);
    ledcAttachPin(LED_GREEN, LED_GREEN_PWM_CHANNEL);
    set_charging_led(0, 0);
    pinMode(LED_BLUE, OUTPUT);
    digitalWrite(LED_BLUE, HIGH);

    // Fully shut down onboard FM8002E speaker amp (GPIO 4 HIGH = <1uA shutdown) and ground DAC input (GPIO 26 LOW)
    pinMode(AUDIO_AMP_SHDN_PIN, OUTPUT);
    digitalWrite(AUDIO_AMP_SHDN_PIN, HIGH);
    pinMode(AUDIO_AMP_PIN, OUTPUT);
    digitalWrite(AUDIO_AMP_PIN, LOW);

    // Initialize onboard BOOT button (GPIO 0) for Pocket Mode toggle
    pinMode(BTN_BOOT, INPUT_PULLUP);

    // Initialize Battery Voltage Sensing on GPIO 34 (ADC1_CH6, ESP32-32E onboard BAT_ADC)
    pinMode(BATTERY_ADC_PIN, INPUT);
    analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);
    update_battery_reading(true);
    update_charging_led();
    uint16_t boot_unloaded_mv = current_battery_mv;
    Serial.printf("[Battery] Hardware ADC (GPIO %d): %d%% (%dmV)\n",
                  BATTERY_ADC_PIN, current_battery_pct, current_battery_mv);

    // 1. Initialize Backlight & TFT Display
    tft.init();
    tft.setRotation(1); // Landscape mode (320x240)
    tft.invertDisplay(true); // Fix inverted/negative colors on CYD (ESP32-2432S028) IPS LCD
    tft.fillScreen(TFT_BLACK);

    // Initialize Backlight PWM (LEDC Channel 0, 5kHz, 8-bit resolution)
    ledcSetup(LCD_BL_PWM_CHANNEL, LCD_BL_PWM_FREQ, LCD_BL_PWM_RES);
    ledcAttachPin(TFT_BL, LCD_BL_PWM_CHANNEL);
    set_backlight_brightness(BRIGHTNESS_FULL);

    // Keep screen pure black during hardware initialization
    tft.setSwapBytes(true);

    // 2. Initialize Mutex
    audio_mutex = xSemaphoreCreateMutex();

    // 3. Initialize Touchscreen (Software SPI bit-bang)
    Serial.println("Initializing CYD Touch Controller...");
    touch.begin();
    touch.setRotation(1);
    touch.setInversion(true, false); // Invert X axis to match landscape screen orientation on CYD

    // 4. Volume initialization
    apply_volume(current_volume);
    Serial.printf("[Volume] Initialized volume: %d%% (%d/127)\n",
                  (current_volume * 100) / 127, current_volume);

    // 5. Initialize MicroSD Card (Hardware VSPI pins: 18, 19, 23, 5)
    Serial.println("Initializing Built-in MicroSD Card...");
    bool sd_ok = false;
    for (int i = 0; i < 5; i++) {
        if (SD.begin(SD_CS, SPI, 20000000)) {
            sd_ok = true;
            break;
        }
        Serial.printf("SD Card init attempt %d failed\n", i + 1);
        delay(400);
    }

    if (!sd_ok) {
        Serial.println("[SD] Init failed! Check if MicroSD card is inserted and FAT32 formatted.");
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("SD Card Mount Failed!", 85, 175);
        tft.drawString("Insert FAT32 card & restart.", 75, 195);
        delay(3000);
    } else {
        Serial.println("[SD] MicroSD Card mounted successfully.");
        // Ensure only /data (system files) and /mp3 (music library) directories exist
        if (!SD.exists(DATA_ROOT_DIR)) {
            SD.mkdir(DATA_ROOT_DIR);
        }
        if (!SD.exists(MUSIC_ROOT_DIR)) {
            SD.mkdir(MUSIC_ROOT_DIR);
        }

        load_favourites_cache();
        load_saved_bt_devices();
        reset_bt_discovery_list();

        Serial.println("[SD /data Files]:");
        File data_dir = SD.open(DATA_ROOT_DIR);
        if (data_dir) {
            File df = data_dir.openNextFile();
            while (df) {
                Serial.printf("  * %s (%d bytes)\n", df.name(), df.size());
                df = data_dir.openNextFile();
            }
            data_dir.close();
        }

        // 6. Check and display splash screen if present in /data
        check_and_show_splash_screen();
    }

    // 7. Initialize MP3 Decoder (allocate decoder buffer before BT stack allocations)
    Serial.printf("[Memory] Free heap before decoder: %u bytes (max block: %u)\n", 
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    decoder.begin();
    decoder.setDataCallback(pcm_data_callback);
    Serial.printf("[Memory] Free heap after decoder: %u bytes (max block: %u)\n", 
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());

    // 8. Initialize Bluetooth A2DP Source (source-only, non-discoverable, instant stack-up)
    Serial.println("Starting Bluetooth A2DP source...");
    a2dp.set_local_name("espWINAMP");
    a2dp.set_auto_reconnect(false); // Controlled auto-connection handled explicitly by Winamp discovery logic
    a2dp.set_avrc_passthru_command_callback(bt_avrc_passthru_cb);
    a2dp.set_volume_control(&linear_volume);
    a2dp.set_on_connection_state_changed(bt_connection_state_cb);
    a2dp.set_on_audio_state_changed(bt_audio_state_cb);
    a2dp.set_task_core(1);
    a2dp.set_task_priority(2);
    a2dp.start(std::vector<const char*>{});

    last_activity_time = millis();
    ui_dirty = true;
    delay(400);

    // Re-anchor battery baseline now that TFT backlight (75%) and Bluetooth A2DP load are active
    update_battery_reading(true);
    update_charging_led();
    Serial.printf("[Battery] Post-boot ADC (load active): %d%% (%dmV, boot delta %+dmV)\n",
                  current_battery_pct, current_battery_mv,
                  (int)current_battery_mv - (int)boot_unloaded_mv);
}

// =========================================================================
// SD Card Scanning & Caching Routines
// =========================================================================
void ensure_favourites_in_artists() {
    load_favourites_cache();
    for (auto it = artists.begin(); it != artists.end(); ) {
        if (it->equalsIgnoreCase("Favourites") || it->equalsIgnoreCase("Favorites")) {
            it = artists.erase(it);
        } else {
            ++it;
        }
    }
    artists.insert(artists.begin(), FAVOURITES_ARTIST_LABEL);
}

void preload_music_library() {
    unsigned long start_ms = millis();
    artists.clear();
    library_index.pool.clear();
    library_index.album_offsets.clear();
    library_index.artist_start.clear();
    library_index.artist_count.clear();
    library_index.preloaded = false;

    struct TempArtistEntry {
        String name;
        uint16_t start;
        uint16_t count;
    };
    std::vector<TempArtistEntry> temp_artists;

    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 100 / portTICK_PERIOD_MS);
    File root = SD.open(MUSIC_ROOT_DIR);
    if (!root || !root.isDirectory()) {
        if (root) root.close();
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
        Serial.printf("[SD] Failed to open music directory: %s\n", MUSIC_ROOT_DIR);
        ensure_favourites_in_artists();
        library_index.preloaded = true;
        ui_dirty = true;
        return;
    }

    File file = root.openNextFile();
    while (file) {
        esp_task_wdt_reset();
        String artist_name = String(file.name());
        bool is_dir = file.isDirectory();
        file.close();

        if (is_dir && artist_name.length() > 0 &&
            artist_name != "System Volume Information" &&
            !artist_name.equalsIgnoreCase("favourites") &&
            !artist_name.equalsIgnoreCase("favorites") &&
            artist_name[0] != '.') {

            String artist_path = String(MUSIC_ROOT_DIR) + "/" + artist_name;
            File artist_dir = SD.open(artist_path);
            std::vector<String> artist_albums;
            bool has_direct_audio = false;

            if (artist_dir && artist_dir.isDirectory()) {
                File child = artist_dir.openNextFile();
                while (child) {
                    esp_task_wdt_reset();
                    String child_name = String(child.name());
                    bool child_is_dir = child.isDirectory();
                    child.close();

                    if (child_is_dir && child_name.length() > 0 && child_name[0] != '.') {
                        artist_albums.push_back(child_name);
                    } else if (!child_is_dir && child_name.length() > 0 && child_name[0] != '.' && child_name[0] != '_') {
                        String lowerChild = child_name;
                        lowerChild.toLowerCase();
                        if (lowerChild.endsWith(".mp3") || lowerChild.endsWith(".wav")) {
                            has_direct_audio = true;
                        }
                    }
                    child = artist_dir.openNextFile();
                }
                artist_dir.close();
            }

            if (!artist_albums.empty() || has_direct_audio) {
                std::sort(artist_albums.begin(), artist_albums.end(), naturalCompare);
                if (has_direct_audio) {
                    artist_albums.insert(artist_albums.begin(), "[Tracks]");
                }

                uint16_t start_idx = (uint16_t)library_index.album_offsets.size();
                for (const auto& alb : artist_albums) {
                    uint32_t off = (uint32_t)library_index.pool.size();
                    library_index.album_offsets.push_back(off);
                    const char* s = alb.c_str();
                    size_t slen = alb.length();
                    library_index.pool.insert(library_index.pool.end(), s, s + slen + 1); // include '\0'
                }
                temp_artists.push_back({artist_name, start_idx, (uint16_t)artist_albums.size()});
            }
        }
        file = root.openNextFile();
    }
    root.close();
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);

    // Sort artists naturally while keeping each artist's (start, count) paired
    std::sort(temp_artists.begin(), temp_artists.end(), [](const TempArtistEntry& a, const TempArtistEntry& b) {
        return naturalCompare(a.name, b.name);
    });

    artists.reserve(temp_artists.size() + 1);
    library_index.artist_start.reserve(temp_artists.size());
    library_index.artist_count.reserve(temp_artists.size());
    for (const auto& item : temp_artists) {
        artists.push_back(item.name);
        library_index.artist_start.push_back(item.start);
        library_index.artist_count.push_back(item.count);
    }

    // Shrink all buffers tightly so zero wasted heap remains before BT allocations
    library_index.pool.shrink_to_fit();
    library_index.album_offsets.shrink_to_fit();
    library_index.artist_start.shrink_to_fit();
    library_index.artist_count.shrink_to_fit();

    ensure_favourites_in_artists();
    artists.shrink_to_fit();
    library_index.preloaded = true;
    ui_dirty = true;

    size_t idx_bytes = library_index.pool.size()
                     + library_index.album_offsets.size() * sizeof(uint32_t)
                     + (library_index.artist_start.size() + library_index.artist_count.size()) * sizeof(uint16_t);
    Serial.printf("[SD] Preloaded %d artists & %d albums into RAM (%u bytes) in %lu ms\n",
                  (int)temp_artists.size(), (int)library_index.album_offsets.size(),
                  (unsigned)idx_bytes, millis() - start_ms);
}

void scan_artists() {
    if (!library_index.preloaded) {
        preload_music_library();
    }
}

void scan_playlists(String artist_name) {
    playlists.clear();

    // Fast path: serve albums directly from the boot-preloaded compact RAM index (0ms, zero SD reads!)
    if (library_index.preloaded) {
        for (size_t i = 1; i < artists.size(); i++) {
            if (artists[i].equals(artist_name)) {
                size_t lib_idx = i - 1;
                if (lib_idx < library_index.artist_start.size()) {
                    uint16_t start = library_index.artist_start[lib_idx];
                    uint16_t count = library_index.artist_count[lib_idx];
                    playlists.reserve(count);
                    for (uint16_t j = 0; j < count; j++) {
                        uint32_t off = library_index.album_offsets[start + j];
                        playlists.push_back(String(library_index.pool.data() + off));
                    }
                    playlists.shrink_to_fit();
                    loaded_playlists_artist = artist_name;
                    Serial.printf("[SD] Loaded %d album(s) for '%s' from RAM index (zero SD access)\n",
                                  (int)playlists.size(), artist_name.c_str());
                    ui_dirty = true;
                    return;
                }
            }
        }
    }

    // Fallback: live single-level scan if artist wasn't in RAM index
    String artist_path = String(MUSIC_ROOT_DIR) + "/" + artist_name;
    std::vector<String> current_albums_on_sd;
    bool has_direct_audio_files = false;

    sd_browsing_active = true;
    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    File artist_dir = SD.open(artist_path);
    if (!artist_dir || !artist_dir.isDirectory()) {
        if (artist_dir) artist_dir.close();
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
        sd_browsing_active = false;
        Serial.printf("Failed to open artist directory: %s\n", artist_path.c_str());
        ui_dirty = true;
        return;
    }
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
    if (is_playing) vTaskDelay(15 / portTICK_PERIOD_MS);

    while (true) {
        esp_task_wdt_reset();
        if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
        File file = artist_dir.openNextFile();
        if (!file) {
            artist_dir.close();
            if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
            break;
        }
        String entry_name = String(file.name());
        bool is_dir = file.isDirectory();
        file.close();
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);

        if (is_dir && entry_name.length() > 0 && entry_name[0] != '.') {
            current_albums_on_sd.push_back(entry_name);
        } else if (!is_dir && entry_name.length() > 0 && entry_name[0] != '.' && entry_name[0] != '_') {
            String lowerCase = entry_name;
            lowerCase.toLowerCase();
            if (lowerCase.endsWith(".mp3") || lowerCase.endsWith(".wav")) {
                has_direct_audio_files = true;
            }
        }

        vTaskDelay((is_playing ? 15 : 1) / portTICK_PERIOD_MS);
    }
    sd_browsing_active = false;

    std::sort(current_albums_on_sd.begin(), current_albums_on_sd.end(), naturalCompare);
    playlists = current_albums_on_sd;
    if (has_direct_audio_files) {
        playlists.insert(playlists.begin(), "[Tracks]");
    }
    playlists.shrink_to_fit();
    loaded_playlists_artist = artist_name;
    Serial.printf("[SD] Live scanned %d album(s) in %s\n", playlists.size(), artist_path.c_str());
    ui_dirty = true;
}

void scan_songs(String full_path) {
    // Reuse in-RAM track list if returning to the active or already-viewed album (zero SD access)
    if (full_path == active_playlist_path && !active_playlist_files.empty()) {
        current_playlist_files = active_playlist_files;
        Serial.printf("[SD] Reused %d active tracks from RAM for %s\n", current_playlist_files.size(), full_path.c_str());
        return;
    }
    if (full_path == viewed_playlist_path && !current_playlist_files.empty()) {
        Serial.printf("[SD] Reused %d viewed tracks from RAM for %s\n", current_playlist_files.size(), full_path.c_str());
        return;
    }

    current_playlist_files.clear();

    // Scan album folder live with audio-friendly mutex yielding after every SD call
    sd_browsing_active = true;
    if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    File playlist_folder = SD.open(full_path);
    if (!playlist_folder || !playlist_folder.isDirectory()) {
        if (playlist_folder) playlist_folder.close();
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
        sd_browsing_active = false;
        Serial.printf("Failed to open playlist folder: %s\n", full_path.c_str());
        return;
    }
    if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
    if (is_playing) vTaskDelay(15 / portTICK_PERIOD_MS);

    while (true) {
        esp_task_wdt_reset();
        if (audio_mutex != NULL) xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
        File file = playlist_folder.openNextFile();
        if (!file) {
            playlist_folder.close();
            if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
            break;
        }
        bool is_dir = file.isDirectory();
        String fileName = String(file.name());
        file.close();
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);

        if (!is_dir && fileName.length() > 0 && fileName[0] != '_' && fileName[0] != '.') {
            String lowerCaseFileName = fileName;
            lowerCaseFileName.toLowerCase();
            if (lowerCaseFileName.endsWith(".mp3")) {
                current_playlist_files.push_back({full_path + "/" + fileName, MP3});
            } else if (lowerCaseFileName.endsWith(".wav")) {
                current_playlist_files.push_back({full_path + "/" + fileName, WAV});
            }
        }
        vTaskDelay((is_playing ? 15 : 1) / portTICK_PERIOD_MS);
    }
    sd_browsing_active = false;

    std::sort(current_playlist_files.begin(), current_playlist_files.end(), [](const Song& a, const Song& b) {
        return naturalCompare(a.path, b.path);
    });
    Serial.printf("[SD] Live scanned %d tracks in %s\n", current_playlist_files.size(), full_path.c_str());
}

// =========================================================================
// Audio Playback Controls
// =========================================================================
void stop_playback() {
    if (is_playing || song_started) {
        Serial.println("Stopping playback...");
        xSemaphoreTake(audio_mutex, portMAX_DELAY);
        is_decoder_active = false;
        is_playing = false;
        song_started = false;
        song_finished = false;
        a2dp.set_data_callback_in_frames(nullptr);
        if (audioFile) {
            audioFile.close();
        }
        current_file_size = 0;
        current_file_position = 0;
        decoder.end();
        memset(pcm_buffer, 0, sizeof(pcm_buffer));
        reset_pcm_buffer();
        xSemaphoreGive(audio_mutex);

        // Cleanly suspend A2DP stream on pause/stop so the speaker resets its buffer instead of starving
        if (is_bt_connected && current_audio_stream_state == ESP_A2D_AUDIO_STATE_STARTED) {
            Serial.println("[A2DP] Suspending audio stream (paused/stopped)");
            a2dp.suspend_media_stream();
        }

        if (paused_song_position == 0) {
            song_elapsed_seconds = 0;
            last_drawn_elapsed_seconds = 0xFFFFFFFF;
            last_drawn_seeker_x = -1;
        }
        memset(spectrum_levels, 0, sizeof(spectrum_levels));
        memset(peak_levels, 0, sizeof(peak_levels));
    }
}

void play_file(String filename, unsigned long seek_position) {
    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    is_decoder_active = false;
    a2dp.set_data_callback_in_frames(nullptr);
    if (audioFile) {
        audioFile.close();
    }
    memset(pcm_buffer, 0, sizeof(pcm_buffer));
    reset_pcm_buffer();
    decoder.end();
    xSemaphoreGive(audio_mutex);

    // Cleanly suspend active A2DP stream while opening/prebuffering the next track so the
    // speaker flushes & re-locks its jitter buffer (prevents drift & 0-frame starvation)
    bool did_suspend = false;
    if (is_bt_connected && current_audio_stream_state == ESP_A2D_AUDIO_STATE_STARTED) {
        a2dp.suspend_media_stream();
        did_suspend = true;
    }

    audioFile = SD.open(filename);

    if (!audioFile) {
        Serial.printf("Failed to open file from SD: %s\n", filename.c_str());
        return;
    }

    current_file_size = audioFile.size();
    current_file_position = audioFile.position();
    song_finished = false;
    diag_sample_rate = 0;
    diag_bitrate = 0;
    diag_channels = 0;

    if (seek_position > 0) {
        if (audioFile.seek(seek_position)) {
            Serial.printf("Resuming from position %lu\n", seek_position);
            while (audioFile.available()) {
                int byte1 = audioFile.read();
                if (byte1 == 0xFF) {
                    int byte2 = audioFile.read();
                    if ((byte2 & 0xE0) == 0xE0) {
                        audioFile.seek(audioFile.position() - 2);
                        break;
                    }
                }
            }
        }
    } else if (current_file_size > 10) {
        // Fast ID3v2 header skip (jumps immediately past large embedded cover art)
        uint8_t id3_hdr[10];
        if (audioFile.read(id3_hdr, 10) == 10 &&
            id3_hdr[0] == 'I' && id3_hdr[1] == 'D' && id3_hdr[2] == '3' &&
            (id3_hdr[6] < 0x80) && (id3_hdr[7] < 0x80) &&
            (id3_hdr[8] < 0x80) && (id3_hdr[9] < 0x80)) {
            uint32_t id3_size = ((uint32_t)id3_hdr[6] << 21) |
                                ((uint32_t)id3_hdr[7] << 14) |
                                ((uint32_t)id3_hdr[8] << 7)  |
                                ((uint32_t)id3_hdr[9]);
            uint32_t audio_start = 10 + id3_size + ((id3_hdr[5] & 0x10) ? 10 : 0);
            if (audio_start < current_file_size) {
                audioFile.seek(audio_start);
                current_file_position = audioFile.position();
                Serial.printf("[MP3] Skipped %u-byte ID3v2 tag\n", audio_start);
            } else {
                audioFile.seek(0);
            }
        } else {
            audioFile.seek(0);
        }
    }

    decoder.begin();
    decoder.setDataCallback(pcm_data_callback);

    unsigned long start_prebuf = millis();
    while (pcm_buffer_len <= (PCM_BUF_SIZE - 2304) && millis() - start_prebuf < 2000) {
        if (read_buf_pos >= read_buf_len) {
            if (!audioFile.available()) break;
            int bytes_read = audioFile.read(read_buffer, sizeof(read_buffer));
            if (bytes_read <= 0) break;
            read_buf_pos = 0;
            read_buf_len = bytes_read;
            current_file_position = audioFile.position();
        }
        int chunk = read_buf_len - read_buf_pos;
        if (chunk > MP3_FEED_SLICE) chunk = MP3_FEED_SLICE;
        decoder.write(read_buffer + read_buf_pos, chunk);
        read_buf_pos += chunk;
    }

    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    a2dp.set_data_callback_in_frames(get_data_frames);
    is_decoder_active = true;
    xSemaphoreGive(audio_mutex);

    if (did_suspend) {
        // Wait briefly for Bluedroid's SUSPEND ACK so START never collides with it
        unsigned long t0 = millis();
        while (current_audio_stream_state == ESP_A2D_AUDIO_STATE_STARTED && millis() - t0 < 150) {
            vTaskDelay(5 / portTICK_PERIOD_MS);
        }
    }

    if (is_bt_connected && current_audio_stream_state != ESP_A2D_AUDIO_STATE_STARTED) {
        last_a2dp_start_req_ms = millis();
        a2dp.ensure_media_started();
    }

    uint32_t approx_elapsed = (seek_position > 0 && current_file_size > 0) ? (seek_position * 180 / current_file_size) : 0;
    song_start_millis = millis() - (approx_elapsed * 1000);
    song_elapsed_seconds = approx_elapsed;
    last_drawn_elapsed_seconds = 0xFFFFFFFF;
    last_drawn_seeker_x = -1;

    is_playing = true;
    song_started = true;
}

void play_wav(String filename, unsigned long seek_position) {
    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    is_decoder_active = false;
    a2dp.set_data_callback_in_frames(nullptr);
    if (audioFile) {
        audioFile.close();
    }
    xSemaphoreGive(audio_mutex);

    bool did_suspend = false;
    if (is_bt_connected && current_audio_stream_state == ESP_A2D_AUDIO_STATE_STARTED) {
        a2dp.suspend_media_stream();
        did_suspend = true;
    }

    WavHeader header;
    if (!parse_wav_header(filename, header)) {
        Serial.printf("[WAV] Failed to parse WAV header: %s\n", filename.c_str());
        return;
    }

    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    audioFile = SD.open(filename);
    if (!audioFile) {
        xSemaphoreGive(audio_mutex);
        Serial.printf("[WAV] Failed to open WAV file: %s\n", filename.c_str());
        return;
    }

    current_file_size = audioFile.size();
    song_finished = false;

    audioFile.seek(header.data_offset);
    if (seek_position > 0) {
        audioFile.seek(header.data_offset + seek_position);
    }
    current_file_position = audioFile.position();

    diag_sample_rate = header.sample_rate;
    diag_bits_per_sample = header.bit_depth;
    diag_channels = header.num_channels;

    a2dp.set_data_callback_in_frames(get_wav_data_frames);
    xSemaphoreGive(audio_mutex);

    Serial.printf("[WAV] Opened %s | fmt=%u %uHz %ubit ch=%u data_off=%lu size=%lu\n",
                  filename.c_str(), header.audio_format, (unsigned)header.sample_rate,
                  header.bit_depth, header.num_channels, (unsigned long)header.data_offset,
                  (unsigned long)current_file_size);

    if (did_suspend) {
        unsigned long t0 = millis();
        while (current_audio_stream_state == ESP_A2D_AUDIO_STATE_STARTED && millis() - t0 < 150) {
            vTaskDelay(5 / portTICK_PERIOD_MS);
        }
    }

    if (is_bt_connected && current_audio_stream_state != ESP_A2D_AUDIO_STATE_STARTED) {
        last_a2dp_start_req_ms = millis();
        a2dp.ensure_media_started();
    }

    uint32_t approx_elapsed = (seek_position > 0 && current_file_size > 0) ? (seek_position * 180 / current_file_size) : 0;
    song_start_millis = millis() - (approx_elapsed * 1000);
    song_elapsed_seconds = approx_elapsed;
    last_drawn_elapsed_seconds = 0xFFFFFFFF;
    last_drawn_seeker_x = -1;

    is_playing = true;
    song_started = true;
}

void play_mp3(String filename, unsigned long seek_position) {
    play_file(filename, seek_position);
}

void play_song(Song song, unsigned long seek_position) {
    Serial.printf("[Audio] %s track %d/%d (%s): %s%s\n",
                  (seek_position > 0) ? "Resuming" : "Playing",
                  active_song_index + 1,
                  (int)active_playlist_files.size(),
                  (song.type == WAV) ? "WAV" : "MP3",
                  song.path.c_str(),
                  is_pocket_mode ? " [POCKET]" : "");
    if (song.type == MP3) {
        play_mp3(song.path, seek_position);
    } else if (song.type == WAV) {
        play_wav(song.path, seek_position);
    }
}

void trigger_bt_discovery() {
    if (!is_scanning && !is_connecting && !is_bt_connected) {
        Serial.println("Starting BT device discovery immediately...");
        reset_bt_discovery_list();
        esp_bt_inq_mode_t mode = ESP_BT_INQ_MODE_GENERAL_INQUIRY;
        uint8_t inquiry_length = 10;
        uint8_t num_responses = 0;
        esp_bt_gap_start_discovery(mode, inquiry_length, num_responses);
        is_scanning = true;
        last_bt_scan_time = millis();
        ui_dirty = true;
    }
}

void update_bt_discovery() {
    if (is_connecting) return;
    if (bt_devices.empty() && !saved_bt_devices.empty()) {
        reset_bt_discovery_list();
    }

    unsigned long now = millis();
    for (auto& dev : bt_devices) {
        bool is_conn = (is_bt_connected && memcmp(dev.address, target_bt_address, ESP_BD_ADDR_LEN) == 0);
        bool detected_now = is_conn || (dev.last_seen > 0 && (now - dev.last_seen < 25000));
        if (dev.is_detected != detected_now) {
            dev.is_detected = detected_now;
            ui_dirty = true;
        }
    }

    if (!is_scanning && !is_connecting && (now - last_bt_scan_time > 12000)) {
        trigger_bt_discovery();
    }
}

void handle_bt_disconnect() {
    Serial.println("[BT] Disconnect detected. Waking screen and returning to BT Discovery.");

    // 1. Wake the display and restore full brightness immediately
    wake_display();

    // 2. Pause/Stop playback safely and save position for resume
    if (audioFile) {
        paused_song_index = active_song_index;
        paused_song_position = current_file_position;
        audioFile.close();
    }
    xSemaphoreTake(audio_mutex, portMAX_DELAY);
    is_decoder_active = false;
    is_playing = false;
    song_started = false;
    song_finished = false;
    a2dp.set_data_callback_in_frames(nullptr);
    decoder.end();
    memset(pcm_buffer, 0, sizeof(pcm_buffer));
    reset_pcm_buffer();
    xSemaphoreGive(audio_mutex);

    memset(spectrum_levels, 0, sizeof(spectrum_levels));
    memset(peak_levels, 0, sizeof(peak_levels));

    // 3. Clear connection states
    is_bt_connected = false;
    is_connecting = false;
    pending_connect = false;
    bt_connected_timestamp = 0;
    peer_supports_abs_volume = false;
    pending_avrc_vol_sync_ms = 0;
    bt_avrc_sync_until_ms = 0;
    apply_volume(current_volume, false);
    current_audio_stream_state = ESP_A2D_AUDIO_STATE_STOPPED;

    // 4. Return to BT_DISCOVERY (stay non-discoverable as an A2DP source)
    currentState = BT_DISCOVERY;
    reset_bt_discovery_list();
    ui_dirty = true;

    // 5. Trigger discovery immediately
    last_bt_scan_time = 0;
    trigger_bt_discovery();
}

void enter_pocket_mode() {
    is_pocket_mode = true;
    is_vol_overlay_open = false;
    sleep_display();
    Serial.println("[PocketMode] ENABLED: Display OFF & Touch LOCKED (press BOOT to unlock)");
}

void exit_pocket_mode() {
    is_pocket_mode = false;
    wake_display();
    Serial.println("[PocketMode] DISABLED: Display ON & Touch UNLOCKED");
}

// =========================================================================
// Low-Power Charging Mode (Hold BOOT 3s while not playing)
// Disables Bluetooth radio, MicroSD card, touch polling, and underclocks
// CPU to 80 MHz so TP4054 charge current goes efficiently into the LiPo.
// Hold BOOT for 3 seconds again to reboot cleanly back into Winamp.
// =========================================================================
void enter_charging_mode() {
    Serial.println("[ChargingMode] Entering low-power Charging Mode (BT OFF, SD OFF, Touch OFF, CPU 80 MHz)...");
    is_charging_mode = true;
    is_pocket_mode = false;
    is_vol_overlay_open = false;

    // 1. Ensure playback is stopped
    stop_playback();

    // 2. Wake display at power-saving 40% brightness and render splash.bmp on black before unmounting SD
    if (!is_display_on) {
        tft.writecommand(0x11); // Sleep Out
        delay(120);
        tft.writecommand(0x29); // Display On
        is_display_on = true;
    }
    is_display_dimmed = true;
    set_backlight_brightness(BRIGHTNESS_DIM);
    tft.fillScreen(TFT_BLACK);

    const char* splash_candidates[] = {"/data/splash.bmp", "/data/boot.bmp"};
    for (int i = 0; i < 2; i++) {
        if (SD.exists(splash_candidates[i])) {
            if (display_bmp_image(splash_candidates[i], 20)) {
                break;
            }
        }
    }

    // 3. Unmount MicroSD card & power down VSPI bus
    SD.end();
    SPI.end();
    Serial.println("[ChargingMode] MicroSD unmounted.");

    // 4. Shut down Bluetooth stack & release BT controller hardware completely
    if (is_scanning) {
        esp_bt_gap_cancel_discovery();
        is_scanning = false;
        delay(100);
    }
    is_bt_connected = false;
    is_connecting = false;
    pending_connect = false;
    a2dp.end(true);
    Serial.println("[ChargingMode] Bluetooth radio disabled.");
    Serial.flush(); // Finish UART TX before switching CPU/PLL clock so log characters aren't garbled

    // 5. Underclock CPU from 240 MHz -> 80 MHz (LEDC APB clock stays 80 MHz -> PWM unchanged)
    setCpuFrequencyMhz(80);
    delay(5);
    Serial.printf("[ChargingMode] CPU underclocked to %u MHz | Free heap: %u bytes\n",
                  getCpuFrequencyMhz(), ESP.getFreeHeap());

    // Trigger load-decrease rebound cooldown so the ~110mA load drop doesn't fake USB plug-in
    charging_mode_cooldown_req = true;

    // Draw initial centered charging gauge + live percentage
    draw_charging_mode_ui(true, false);

    // Wait for the user to release BOOT from the entry 3-second hold
    while (digitalRead(BTN_BOOT) == LOW) {
        update_charging_led();
        delay(25);
    }

    unsigned long last_bat_ms = millis() - 1000;
    unsigned long last_anim_ms = millis();
    unsigned long last_log_ms = millis();
    unsigned long boot_press_start = 0;

    // Self-contained minimal Charging Mode loop (touch OFF, BT OFF, SD OFF; tap BOOT to toggle screen)
    for (;;) {
        unsigned long now = millis();

        // 1. Update battery voltage & UI every 1 second (same unified cadence/logic as Normal Mode)
        if (now - last_bat_ms >= 1000) {
            last_bat_ms = now;
            int old_pct = current_battery_pct;
            bool old_chg = is_usb_charging;
            bool old_full = is_usb_full;
            update_battery_reading();
            if (is_display_on &&
                (is_usb_charging != old_chg || is_usb_full != old_full || current_battery_pct != old_pct)) {
                draw_charging_mode_ui(false, false);
            }
        }

        // 2. Smooth Red -> Yellow -> Green bar animation every 350ms while actively charging & screen ON
        if (is_display_on && is_usb_charging && !is_usb_full && (now - last_anim_ms >= 350)) {
            last_anim_ms = now;
            bat_charge_anim_step = (bat_charge_anim_step + 1) % 7;
            draw_charging_mode_ui(false, true);
        }

        // 3. Onboard RGB Charging Glow LED (Red -> Orange -> Yellow -> Green breathing, steady green when full)
        update_charging_led();

        // 4. Periodic 3-second serial status log
        if (now - last_log_ms >= 3000) {
            last_log_ms = now;
            const char* scr_tag = is_display_on ? "" : " | SCREEN OFF";
            if (is_usb_charging) {
                Serial.printf("[ChargingMode] Bat(USB): %s %d%% (%dmV) | CPU: %uMHz%s\n",
                              is_usb_full ? "FULL" : "CHG",
                              is_usb_full ? 100 : current_battery_pct,
                              current_battery_mv, getCpuFrequencyMhz(), scr_tag);
            } else {
                Serial.printf("[ChargingMode] Bat(ADC): %d%% (%dmV) | Waiting for USB | CPU: %uMHz%s\n",
                              current_battery_pct, current_battery_mv, getCpuFrequencyMhz(), scr_tag);
            }
        }

        // 5. BOOT button: single tap toggles display ON/OFF (max charge speed); 3-second hold reboots into Winamp
        if (digitalRead(BTN_BOOT) == LOW) {
            if (boot_press_start == 0) {
                boot_press_start = now;
            } else if (now - boot_press_start >= 3000) {
                if (is_display_on) {
                    tft.fillRect(0, 218, SCREEN_WIDTH, 20, TFT_BLACK);
                    tft.setTextSize(1);
                    tft.setTextColor(0x07FF, TFT_BLACK);
                    const char* msg = "Rebooting into Winamp...";
                    tft.drawString(msg, (SCREEN_WIDTH - tft.textWidth(msg)) / 2, 222);
                }
                Serial.println("[ChargingMode] 3s BOOT hold detected -> Rebooting into Winamp...");
                Serial.flush();
                delay(200);
                ESP.restart();
            }
        } else if (boot_press_start != 0) {
            unsigned long held_ms = now - boot_press_start;
            boot_press_start = 0;
            if (held_ms >= 40 && held_ms < 3000) {
                if (is_display_on) {
                    is_display_on = false;
                    set_backlight_brightness(BRIGHTNESS_OFF);
                    tft.writecommand(0x10); // ILI9341 Sleep In (GRAM preserved, ~0mA panel + backlight)
                    Serial.println("[ChargingMode] Display OFF (tap BOOT to wake; RGB LED remains active)");
                } else {
                    tft.writecommand(0x11); // ILI9341 Sleep Out
                    delay(120);
                    is_display_on = true;
                    set_backlight_brightness(BRIGHTNESS_DIM);
                    draw_charging_mode_ui(true, false); // splash.bmp at y=20..84 is preserved in GRAM
                    Serial.println("[ChargingMode] Display ON");
                }
            }
        }

        delay(35);
    }
}

// =========================================================================
// Main Loop
// =========================================================================
void loop() {
    // Handle asynchronous BT disconnect: wake display, return to discovery, and trigger inquiry immediately
    if (pending_bt_disconnect) {
        pending_bt_disconnect = false;
        handle_bt_disconnect();
    }

    // --- 1. Touch Screen Handling (completely disabled while Pocket Mode is active) ---
    int touch_x = -1, touch_y = -1;
    bool is_touching = is_pocket_mode ? false : touch.getTouch(touch_x, touch_y);

    // 2-sample consecutive debounce filter to eliminate transient PWM EMI spikes
    static int touch_consecutive_count = 0;
    if (is_touching) {
        touch_consecutive_count++;
    } else {
        touch_consecutive_count = 0;
    }
    bool debounced_touch = (!is_pocket_mode && touch_consecutive_count >= 2);

    static bool was_touching = false;
    static unsigned long last_touch_time = 0;
    if (is_pocket_mode) {
        was_touching = false;
    }

    // --- 1.1 Remote Bluetooth Volume & Transport Events ---
    // Remote BT commands always take effect (including in Pocket Mode),
    // but never wake the display or re-enable touch while Pocket Mode is active.
    if (pending_remote_volume >= 0) {
        int rvol = pending_remote_volume;
        pending_remote_volume = -1;
        if (a2dp.is_connected() && (!is_vol_overlay_open || !debounced_touch)) {
            if ((bt_avrc_sync_until_ms > 0 && millis() < bt_avrc_sync_until_ms) ||
                (millis() - last_local_vol_change_ms < 350)) {
                // Ignore initial post-connect speaker volume or stale AVRCP echo from our own drag
                linear_volume.set_volume_factor(current_volume);
            } else if (rvol != current_volume) {
                apply_volume(rvol, false); // Already set on peer; do not echo back over AVRCP
                if (!is_pocket_mode) {
                    last_activity_time = millis();
                    if (!is_display_on || is_display_dimmed) {
                        wake_display();
                    }
                    if (is_vol_overlay_open) {
                        vol_overlay_last_interaction = millis();
                        draw_vol_overlay(true);
                    }
                    draw_winamp_footer(true, true);
                } else {
                    ui_dirty = true; // Refresh footer when Pocket Mode exits
                }
                Serial.printf("[Volume] Peer BT device set absolute volume: %d%% (%d/127)%s\n",
                              (current_volume * 100) / 127, current_volume,
                              is_pocket_mode ? " [PocketMode]" : "");
            } else {
                // Volume matched, still refresh factor in case peer_supports_abs_volume just turned true
                linear_volume.set_volume_factor(current_volume);
            }
        }
    }

    // Delayed AVRCP absolute volume sync (handles devices whose AVRCP channel finishes after A2DP)
    if (pending_avrc_vol_sync_ms > 0 && is_bt_connected && millis() >= pending_avrc_vol_sync_ms) {
        pending_avrc_vol_sync_ms = 0;
        send_bt_absolute_volume(current_volume);
        Serial.printf("[Volume] Synced AVRCP absolute volume to peer: %d%% (%d/127)\n",
                      (current_volume * 100) / 127, current_volume);
    }

    if (pending_volume_step != 0) {
        int step = pending_volume_step;
        pending_volume_step = 0;
        if (a2dp.is_connected() && (!is_vol_overlay_open || !debounced_touch)) {
            int new_vol = constrain(current_volume + step, 0, 127);
            if (new_vol != current_volume) {
                apply_volume(new_vol);
                if (!is_pocket_mode) {
                    last_activity_time = millis();
                    if (!is_display_on || is_display_dimmed) {
                        wake_display();
                    }
                    if (is_vol_overlay_open) {
                        vol_overlay_last_interaction = millis();
                        draw_vol_overlay(true);
                    }
                    draw_winamp_footer(true, true);
                } else {
                    ui_dirty = true; // Refresh footer when Pocket Mode exits
                }
                Serial.printf("[Volume] Peer BT device stepped volume: %d%% (%d/127)%s\n",
                              (current_volume * 100) / 127, current_volume,
                              is_pocket_mode ? " [PocketMode]" : "");
            }
        }
    }

    if (pending_remote_transport != -1) {
        int cmd = pending_remote_transport;
        pending_remote_transport = -1;
        if (!is_pocket_mode) {
            last_activity_time = millis();
            if (!is_display_on || is_display_dimmed) {
                wake_display();
            }
        }

        if (cmd == NEXT_TRACK || cmd == PREV_TRACK) {
            if (!active_playlist_files.empty()) {
                if (cmd == NEXT_TRACK) {
                    if (is_shuffle_enabled && !shuffle_order.empty()) {
                        shuffle_pos++;
                        if (shuffle_pos >= (int)shuffle_order.size()) init_shuffle_order(-1);
                        active_song_index = shuffle_order[shuffle_pos];
                    } else {
                        active_song_index = (active_song_index + 1) % active_playlist_files.size();
                    }
                } else {
                    if (is_shuffle_enabled && !shuffle_order.empty()) {
                        shuffle_pos = (shuffle_pos - 1 + (int)shuffle_order.size()) % (int)shuffle_order.size();
                        active_song_index = shuffle_order[shuffle_pos];
                    } else {
                        active_song_index = (active_song_index - 1 + active_playlist_files.size()) % active_playlist_files.size();
                    }
                }
                playback_stopped_by_user = false;
                current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
                play_song(active_playlist_files[active_song_index], 0);
                if (currentState == PLAYER && is_viewing_active_playlist()) {
                    selected_song_in_player = active_song_index;
                    calculate_scroll_offset(selected_song_in_player, current_playlist_files.size(), player_scroll_offset, 5);
                }
                ui_dirty = true;
            }
        } else {
            handle_button_press((Button)cmd);
        }
    }

    if (debounced_touch && !was_touching) {
        was_touching = true;

        if (!is_display_on || is_display_dimmed) {
            wake_display();
        } else if (millis() >= touch_ignore_until) {
            last_activity_time = millis();
            if (millis() - last_touch_time > 250) {
                last_touch_time = millis();
                process_touch(touch_x, touch_y);
            }
        }
    } else if (debounced_touch && was_touching) {
        // Continuous touch dragging for volume overlay slider (strictly bounded to slider track)
        if (is_vol_overlay_open && is_display_on && !is_display_dimmed) {
            static unsigned long last_vol_drag_ms = 0;
            if (millis() - last_vol_drag_ms >= 50) {
                last_vol_drag_ms = millis();
                if (touch_y >= 180 && touch_y <= 216 && touch_x >= 136 && touch_x <= 286) {
                    set_volume_from_touch_x(touch_x);
                    vol_overlay_last_interaction = millis();
                    last_activity_time = millis();
                }
            }
        }
    } else if (!debounced_touch && was_touching) {
        was_touching = false;
    }

    // Auto-dismiss volume overlay after 5 seconds of inactivity
    if (is_vol_overlay_open && (millis() - vol_overlay_last_interaction > 5000)) {
        close_vol_overlay();
    }

    // --- 2. Onboard BOOT Button (GPIO 0): Short Press = Pocket Mode | 3s Hold (when idle) = Charging Mode ---
    static bool boot_btn_prev = HIGH;
    static unsigned long boot_press_start_ms = 0;
    static unsigned long last_boot_action_ms = 0;
    static bool boot_long_handled = false;
    bool boot_btn_curr = digitalRead(BTN_BOOT);
    unsigned long boot_now = millis();

    if (boot_btn_prev == HIGH && boot_btn_curr == LOW) {
        // Press started
        boot_press_start_ms = boot_now;
        boot_long_handled = false;
    } else if (boot_btn_curr == LOW && !boot_long_handled && boot_press_start_ms > 0) {
        // Held continuously for 3 seconds -> enter Charging Mode (only when not actively playing)
        if (boot_now - boot_press_start_ms >= 3000) {
            boot_long_handled = true;
            last_boot_action_ms = boot_now;
            if (!is_playing) {
                enter_charging_mode();
            } else {
                Serial.println("[ChargingMode] Ignored 3s BOOT hold while playing (pause/stop first)");
            }
        }
    } else if (boot_btn_prev == LOW && boot_btn_curr == HIGH) {
        // Released before 3 seconds -> single-click toggles Pocket Mode
        if (!boot_long_handled && (boot_now - last_boot_action_ms >= 350)) {
            last_boot_action_ms = boot_now;
            if (is_pocket_mode) {
                exit_pocket_mode();
            } else {
                enter_pocket_mode();
            }
        }
        boot_press_start_ms = 0;
        boot_long_handled = false;
    }
    boot_btn_prev = boot_btn_curr;

    // --- 3. Periodic Diagnostics Logging ---
    static unsigned long last_heap_log = 0;
    if (millis() - last_heap_log > 3000) {
        int vol_pct = (current_volume * 100) / 127;
        const char* pocket_tag = is_pocket_mode ? " | POCKET" : "";
        if (is_usb_charging) {
            Serial.printf("Free heap: %d bytes | Vol: %d%% (%d/127) | Bat(USB): %s (%dmV) | Audio: %dHz %dbit ch=%d%s\n",
                          ESP.getFreeHeap(), vol_pct, current_volume, is_usb_full ? "FULL" : "CHG", current_battery_mv, diag_sample_rate, diag_bits_per_sample, diag_channels, pocket_tag);
        } else {
            Serial.printf("Free heap: %d bytes | Vol: %d%% (%d/127) | Bat(ADC): %d%% (%dmV) | Audio: %dHz %dbit ch=%d%s\n",
                          ESP.getFreeHeap(), vol_pct, current_volume, current_battery_pct, current_battery_mv, diag_sample_rate, diag_bits_per_sample, diag_channels, pocket_tag);
        }
        last_heap_log = millis();
    }

    // --- 3.1 Periodic Battery Voltage Tracking (Every 1s) & UI Update ---
    if (bat_pct_peek_until > 0 && millis() >= bat_pct_peek_until) {
        bat_pct_peek_until = 0;
        if (is_display_on) {
            draw_battery_indicator(true);
        }
    }

    static unsigned long last_bat_calc = 0;
    if (millis() - last_bat_calc >= 1000) {
        last_bat_calc = millis();
        int old_pct = current_battery_pct;
        bool old_charging = is_usb_charging;
        bool old_full = is_usb_full;
        update_battery_reading();
        if (is_display_on) {
            bool peeking_pct = (bat_pct_peek_until > 0 && millis() < bat_pct_peek_until);
            if (is_usb_charging != old_charging || ((!is_usb_charging || peeking_pct) && current_battery_pct != old_pct)) {
                draw_battery_indicator(true);
            } else if (is_usb_charging && is_usb_full != old_full) {
                draw_battery_indicator(false, true);
            }
        }
    }

    // --- 3.2 USB Charging Battery Bar Animation (Red -> Yellow -> Green every 350ms while charging) ---
    static unsigned long last_bat_anim = 0;
    if (is_usb_charging && !is_usb_full && is_display_on && (millis() - last_bat_anim >= 350)) {
        last_bat_anim = millis();
        bat_charge_anim_step = (bat_charge_anim_step + 1) % 7;
        draw_battery_indicator(false, true);
    }

    // --- 3.3 Onboard RGB Charging Glow LED (works even when display is off in Pocket Mode) ---
    update_charging_led();

    // --- 4. Smooth Marquee Animation for List Screens (Zero Full-Screen Redraws) ---
    static unsigned long last_list_marquee_tick = 0;
    if (currentState != PLAYER && is_display_on && (millis() - last_list_marquee_tick >= 35)) {
        last_list_marquee_tick = millis();
        update_winamp_list_marquee();
    }

    // Delete confirmation timeout (BT_DISCOVERY screen)
    if (delete_confirm_pending && millis() >= delete_confirm_until) {
        delete_confirm_pending = false;
        ui_dirty = true;
    }

    // --- 5. Power Management (Two-Stage Dim & Screen Timeout) ---
    unsigned long inactive_duration = millis() - last_activity_time;

    if (is_display_on) {
        if (inactive_duration >= SCREEN_OFF_TIMEOUT) {
            // Stage 2: Turn off display driver IC and backlight completely after 60s
            sleep_display();
        } else if (inactive_duration >= SCREEN_DIM_TIMEOUT) {
            // Stage 1: Dim backlight to 40% after 30s
            if (!is_display_dimmed) {
                is_display_dimmed = true;
                set_backlight_brightness(BRIGHTNESS_DIM);
                Serial.println("[Display] Backlight dimmed to 40% after 30s of inactivity");
            }
        }
    }

    // --- 6. State Machine Update Functions ---
    switch (currentState) {
        case STARTUP:
            currentState = BT_DISCOVERY;
            ui_dirty = true;
            break;
        case BT_DISCOVERY:
        case BT_CONNECTING:
            if (is_bt_connected) {
                if (bt_connected_timestamp == 0) {
                    bt_connected_timestamp = millis();
                    peer_supports_abs_volume = false;
                    bt_avrc_sync_until_ms = bt_connected_timestamp + 2000;
                    pending_avrc_vol_sync_ms = bt_connected_timestamp + 1500;
                    Serial.println("[BT] Connected! Allowing A2DP services to stabilize (600ms)...");
                    esp_bt_gap_read_remote_name(target_bt_address);
                    if (connected_bt_name.length() > 0 && connected_bt_name.indexOf(':') == -1) {
                        add_or_update_saved_device(target_bt_address, connected_bt_name);
                    }
                    apply_volume(current_volume, false);
                }

                if (millis() - bt_connected_timestamp >= 600) {
                    bt_connected_timestamp = 0;
                    is_connecting = false;
                    pending_connect = false;
                    apply_volume(current_volume, true);
                    Serial.println("[BT] Services ready. Navigating directly to UI.");
                    currentState = (paused_song_index != -1) ? PLAYER : ARTIST_SELECTION;
                    ui_dirty = true;
                }
            } else if (currentState == BT_DISCOVERY) {
                update_bt_discovery();
            } else if (currentState == BT_CONNECTING) {
                if (!is_connecting && !pending_connect && (millis() - connection_start_time > 2500)) {
                    Serial.println("Connection attempt failed. Returning to discovery.");
                    a2dp.disconnect();
                    handle_bt_disconnect();
                } else if (millis() - connection_start_time > 10000) {
                    Serial.println("Connection timeout. Returning to discovery.");
                    a2dp.disconnect();
                    for (auto& s : saved_bt_devices) {
                        if (memcmp(s.address, target_bt_address, ESP_BD_ADDR_LEN) == 0) {
                            s.last_seen = 0;
                        }
                    }
                    for (auto& d : bt_devices) {
                        if (memcmp(d.address, target_bt_address, ESP_BD_ADDR_LEN) == 0) {
                            d.last_seen = 0;
                            d.is_detected = false;
                        }
                    }
                    handle_bt_disconnect();
                }
            }
            break;
        case ARTIST_SELECTION:
            if (!is_bt_connected) {
                handle_bt_disconnect();
            } else if (artists.empty()) {
                scan_artists();
            }
            break;
        case PLAYLIST_SELECTION:
            if (!is_bt_connected) {
                handle_bt_disconnect();
            } else if (playlists.empty() && selected_artist < artists.size()) {
                scan_playlists(artists[selected_artist]);
            }
            break;
        case PLAYER:
            if (!is_bt_connected) {
                handle_bt_disconnect();
            } else if (paused_song_index != -1 && !active_playlist_files.empty()) {
                // Recover playback after BT reconnected
                active_song_index = paused_song_index;
                play_song(active_playlist_files[active_song_index], paused_song_position);
                paused_song_index = -1;
                paused_song_position = 0;
            }
            break;
    }

    handle_audio_playback();

    // --- 8. Render UI ---
    if (is_display_on && ui_dirty) {
        ui_dirty = false;
        switch (currentState) {
            case BT_DISCOVERY: {
                std::vector<String> dev_names;
                for (const auto& dev : bt_devices) dev_names.push_back(dev.name);
                render_winamp_list("BT DISCOVERY", dev_names, selected_bt_device, bt_discovery_scroll_offset, false);
                break;
            }
            case BT_CONNECTING:
                render_winamp_connecting();
                break;
            case ARTIST_SELECTION: {
                render_winamp_list("ARTISTS", artists, selected_artist, artist_scroll_offset, false);
                break;
            }
            case PLAYLIST_SELECTION: {
                String artist_name = (selected_artist < artists.size()) ? artists[selected_artist] : "";
                artist_name.toUpperCase();
                String title = "WINAMP PLAYLIST - " + (artist_name.length() > 0 ? artist_name : "ALBUMS");
                render_winamp_list(title.c_str(), playlists, selected_playlist, playlist_scroll_offset, true);
                break;
            }
            case PLAYER: {
                render_winamp_player();
                break;
            }
        }
        if (is_vol_overlay_open) {
            draw_vol_overlay(false);
        }
    }

    // Periodic dynamic UI refresh for player (clock, spectrum, marquee, progress, volume)
    static unsigned long last_player_ui_tick = 0;
    if (currentState == PLAYER && is_display_on && (millis() - last_player_ui_tick >= 50)) {
        last_player_ui_tick = millis();

        if (is_playing) {
            song_elapsed_seconds = (millis() - song_start_millis) / 1000;
            draw_winamp_time(song_elapsed_seconds);
            draw_spectrum_analyzer();
            draw_progress_seeker();
        } else {
            draw_spectrum_analyzer();
            draw_winamp_time(song_elapsed_seconds);
        }

        // Marquee title & album animation (cached strings to avoid heap churn every 50ms)
        const Song* marquee_song = nullptr;
        int marquee_track_num = 1;
        if (!active_playlist_files.empty() && active_song_index < active_playlist_files.size() && (is_playing || paused_song_position > 0)) {
            marquee_song = &active_playlist_files[active_song_index];
            marquee_track_num = active_song_index + 1;
        } else if (!current_playlist_files.empty() && selected_song_in_player < current_playlist_files.size()) {
            marquee_song = &current_playlist_files[selected_song_in_player];
            marquee_track_num = selected_song_in_player + 1;
        }

        if (marquee_song != nullptr) {
            static String cached_m_path = "";
            static int cached_m_track = -1;
            static String cached_m_title = "";
            static String cached_m_album = "";

            if (cached_m_track != marquee_track_num || cached_m_path != marquee_song->path) {
                cached_m_path = marquee_song->path;
                cached_m_track = marquee_track_num;
                String sname = get_song_title(cached_m_path);
                String artist = get_current_artist_name();
                cached_m_title = String(marquee_track_num) + ". " + (artist.length() > 0 ? artist + " - " : "") + sname;
                cached_m_album = get_current_album_name();
                draw_dynamic_text(cached_m_title, 23, 92, 218, true, 1, WA_TEXT_GREEN, TFT_BLACK);
                if (cached_m_album.length() > 0) {
                    draw_dynamic_text(cached_m_album, 40, 92, 218, true, 0, WA_TEXT_GREEN, TFT_BLACK);
                }
            } else {
                if (is_marquee_active[1]) {
                    draw_dynamic_text(cached_m_title, 23, 92, 218, true, 1, WA_TEXT_GREEN, TFT_BLACK);
                }
                if (is_marquee_active[0] && cached_m_album.length() > 0) {
                    draw_dynamic_text(cached_m_album, 40, 92, 218, true, 0, WA_TEXT_GREEN, TFT_BLACK);
                }
            }
        }
    }
    delay(40);
}

// =========================================================================
// Touch Input Processing
// =========================================================================
void process_touch(int tx, int ty) {
    Serial.printf("Touch at (%d, %d), state=%d\n", tx, ty, currentState);

    // If volume overlay is open, intercept touches exclusively
    if (is_vol_overlay_open) {
        handle_vol_overlay_touch(tx, ty);
        return;
    }

    // Footer touch: VOL readout taps toggle/open volume overlay
    if (ty >= 220 && tx >= 200) {
        open_vol_overlay();
        touch_ignore_until = millis() + 300;
        return;
    }

    // Footer touch: Battery icon taps (x: 130..190, y: 220..240)
    // While on USB charging: peek current battery % for 5s without exiting charging mode.
    // While on battery: force an immediate fresh ADC reading.
    if (ty >= 220 && tx >= 130 && tx <= 190) {
        if (is_usb_charging) {
            current_battery_pct = mv_to_battery_percentage(current_battery_mv);
            bat_pct_peek_until = millis() + 5000;
            draw_battery_indicator(true);
            Serial.printf("[Battery] Peeking charge level while on USB: %d%% (%dmV)\n", current_battery_pct, current_battery_mv);
        } else {
            update_battery_reading(true);
            draw_battery_indicator(true);
            Serial.printf("[Battery] Refreshed ADC reading: %d%% (%dmV)\n", current_battery_pct, current_battery_mv);
        }
        touch_ignore_until = millis() + 400;
        return;
    }

    // Header touch: Inversion toggle if top-left "WINAMP" title is tapped
    if (ty <= 18 && tx <= 65) {
        static bool is_inv = true;
        is_inv = !is_inv;
        tft.invertDisplay(is_inv);
        ui_dirty = true;
        Serial.printf("[Display] Inversion toggled: %d\n", is_inv);
        return;
    }

    if (currentState == PLAYER) {
        // 1. Header navigation: tapping titlebar returns to Selection
        if (ty <= 18 && tx > 65 && tx < 280) {
            if (viewed_playlist_path == "FAVOURITES" || (selected_artist == 0 && !artists.empty() && artists[0].equalsIgnoreCase(FAVOURITES_ARTIST_LABEL))) {
                currentState = ARTIST_SELECTION;
            } else {
                currentState = PLAYLIST_SELECTION;
            }
            ui_dirty = true;
            touch_ignore_until = millis() + 500;
            Serial.println("[Player] Header navigation -> Return to Selection");
            return;
        }

        // 2. Star / Favourite Button (x: 265..315, y: 46..68)
        if (ty >= 46 && ty <= 68 && tx >= 265 && tx <= 315) {
            int active_idx = get_active_player_song_index();
            if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                String song_path = current_playlist_files[active_idx].path;
                bool is_fav = toggle_song_favourite(song_path);
                bool shown_fav = current_playlist_files.is_fav_backed() ? !current_playlist_files.empty() : is_fav;
                current_song_is_favourite = shown_fav;
                draw_player_fav_button(shown_fav);
                draw_player_playlist_rows();
                touch_ignore_until = millis() + 400;
                return;
            }
        }

        // 3. Progress seeker bar touch (x: 6..313, y: 68..84)
        if (ty >= 68 && ty <= 84 && tx >= 6 && tx <= 313 && current_file_size > 0) {
            float seek_ratio = (float)(tx - 6 - (THUMB_PROGRESS_W / 2)) / (308.0f - THUMB_PROGRESS_W);
            seek_ratio = constrain(seek_ratio, 0.0f, 1.0f);
            uint32_t seek_pos = (uint32_t)(seek_ratio * current_file_size);
            if (xSemaphoreTake(audio_mutex, 100 / portTICK_PERIOD_MS) == pdTRUE) {
                if (audioFile) {
                    audioFile.seek(seek_pos);
                    reset_pcm_buffer();
                    if (is_decoder_active) {
                        decoder.resetForNextSong();
                    }
                    current_file_position = audioFile.position();
                }
                xSemaphoreGive(audio_mutex);
            }
            uint32_t approx_elapsed = (uint32_t)(seek_ratio * 180.0f);
            song_start_millis = millis() - (approx_elapsed * 1000);
            song_elapsed_seconds = approx_elapsed;
            draw_progress_seeker(true);
            draw_winamp_time(song_elapsed_seconds, true);
            Serial.printf("[Touch] Seek to %lu (%d%%)\n", seek_pos, (int)(seek_ratio * 100));
            return;
        }

        // 4. Transport Buttons Bar (y: 84 to 120) - 6 Buttons across 320 width:
        // 1. |<< (PREV) | 2. > PLAY / || PAUSE | 3. [] STOP | 4. >>| (NEXT) | 5. EJECT (return) | 6. SHUF (shuffle toggle)
        if (ty >= 84 && ty <= 120) {
            if (tx < 53) {
                handle_button_press(PREV_TRACK);
                draw_player_playlist_rows();
                int active_idx = get_active_player_song_index();
                if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                    draw_player_fav_button(is_song_in_favourites(current_playlist_files[active_idx].path));
                }
                return;
            } else if (tx >= 53 && tx < 107) {
                handle_button_press(TOGGLE_PLAY);
                draw_player_transport_buttons();
                draw_player_playlist_rows();
                int active_idx = get_active_player_song_index();
                if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                    draw_player_fav_button(is_song_in_favourites(current_playlist_files[active_idx].path));
                }
                return;
            } else if (tx >= 107 && tx < 161) {
                handle_button_press(STOP);
                draw_player_transport_buttons();
                draw_player_playlist_rows();
                int active_idx = get_active_player_song_index();
                if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                    draw_player_fav_button(is_song_in_favourites(current_playlist_files[active_idx].path));
                }
                return;
            } else if (tx >= 161 && tx < 215) {
                handle_button_press(NEXT_TRACK);
                draw_player_playlist_rows();
                int active_idx = get_active_player_song_index();
                if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                    draw_player_fav_button(is_song_in_favourites(current_playlist_files[active_idx].path));
                }
                return;
            } else if (tx >= 215 && tx < 269) {
                if (viewed_playlist_path == "FAVOURITES" || (selected_artist == 0 && !artists.empty() && artists[0].equalsIgnoreCase(FAVOURITES_ARTIST_LABEL))) {
                    currentState = ARTIST_SELECTION;
                } else {
                    currentState = PLAYLIST_SELECTION;
                }
                ui_dirty = true;
                touch_ignore_until = millis() + 500;
                Serial.println("[Player] Navigation: EJECT button tapped");
                return;
            } else {
                handle_button_press(TOGGLE_SHUFFLE);
                draw_player_shuffle_button();
                draw_player_playlist_rows();
                touch_ignore_until = millis() + 400;
                return;
            }
        }

        // 5. Playlist Window Track Rows (y: 108 to 218, 5 visible rows of 22px pitch)
        if (ty >= 108 && ty <= 218) {
            int row = (ty - 108) / 22;
            if (row >= 5) row = 4;
            int clicked_index = player_scroll_offset + row;
            if (clicked_index < current_playlist_files.size()) {
                if (selected_song_in_player == clicked_index) {
                    handle_button_press(SELECT);
                } else {
                    selected_song_in_player = clicked_index;
                    sync_shuffle_position(selected_song_in_player);
                    draw_player_playlist_rows();
                    int active_idx = get_active_player_song_index();
                    if (active_idx >= 0 && active_idx < (int)current_playlist_files.size()) {
                        draw_player_fav_button(is_song_in_favourites(current_playlist_files[active_idx].path));
                    }
                }
                return;
            }
        }
        return;
    }

    // --- LIST SCREENS (BT_DISCOVERY, ARTIST_SELECTION, PLAYLIST_SELECTION) ---
    // Bottom Navigation Bar (y: 198 to 219)
    if (ty >= 198 && ty < 220) {
        if (currentState == BT_DISCOVERY) {
            if (tx < 64) {
                delete_confirm_pending = false;
                handle_button_press(UP);
                return;
            } else if (tx >= 64 && tx < 130) {
                delete_confirm_pending = false;
                handle_button_press(SELECT);
                return;
            } else if (tx >= 130 && tx < 192) {
                delete_confirm_pending = false;
                handle_button_press(DOWN);
                return;
            } else if (tx >= 192 && tx < 254) {
                handle_bt_delete_button();
                touch_ignore_until = millis() + 400;
                return;
            } else if (tx >= 254) {
                delete_confirm_pending = false;
                is_scanning = false;
                reset_bt_discovery_list();
                ui_dirty = true;
                touch_ignore_until = millis() + 500;
                return;
            }
        } else if (currentState == ARTIST_SELECTION) {
            if (tx < 108) {
                handle_button_press(UP);
                return;
            } else if (tx >= 108 && tx < 212) {
                handle_button_press(SELECT);
                return;
            } else {
                handle_button_press(DOWN);
                return;
            }
        } else {
            if (tx < 80) {
                handle_button_press(UP);
                return;
            } else if (tx >= 80 && tx < 160) {
                handle_button_press(SELECT);
                return;
            } else if (tx >= 160 && tx < 240) {
                handle_button_press(DOWN);
                return;
            } else if (tx >= 240) {
                if (currentState == PLAYLIST_SELECTION) {
                    currentState = ARTIST_SELECTION;
                    ui_dirty = true;
                    touch_ignore_until = millis() + 500;
                }
                return;
            }
        }
    }

    // List Items Area (y: 18 to 198, 8 visible items of 22px)
    if (ty >= 18 && ty < 198) {
        int row = (ty - 19) / 22;
        if (row < 0) row = 0;
        if (row >= 8) row = 7;
        if (currentState == BT_DISCOVERY) {
            int clicked = bt_discovery_scroll_offset + row;
            if (clicked < bt_devices.size()) {
                if (clicked == selected_bt_device) {
                    delete_confirm_pending = false;
                    handle_button_press(SELECT);
                } else {
                    selected_bt_device = clicked;
                    delete_confirm_pending = false;
                    ui_dirty = true;
                    touch_ignore_until = millis() + 250;
                }
            }
        } else if (currentState == ARTIST_SELECTION) {
            int clicked = artist_scroll_offset + row;
            if (clicked < artists.size()) {
                selected_artist = clicked;
                handle_button_press(SELECT);
            }
        } else if (currentState == PLAYLIST_SELECTION) {
            int clicked = playlist_scroll_offset + row;
            if (clicked < (int)playlists.size()) {
                selected_playlist = clicked;
                handle_button_press(SELECT);
            }
        }
    }
}

// =========================================================================
// Button & Action Handler
// =========================================================================
void handle_button_press(Button button) {
    if (!is_pocket_mode) {
        last_activity_time = millis();
        if (is_display_dimmed) {
            is_display_dimmed = false;
            set_backlight_brightness(BRIGHTNESS_FULL);
        }
    }

    // Transport Action: STOP (Stops audio and resets seek position to 0)
    if (button == STOP) {
        playback_stopped_by_user = true;
        paused_song_position = 0;
        stop_playback();
        ui_dirty = true;
        Serial.println("[Player] [] STOP: Playback stopped, position reset");
        return;
    }

    // Transport Action: TOGGLE_SHUFFLE
    if (button == TOGGLE_SHUFFLE) {
        is_shuffle_enabled = !is_shuffle_enabled;
        if (is_shuffle_enabled) {
            init_shuffle_order(active_song_index);
            Serial.printf("[Player] Shuffle ENABLED (seed track %d of %d)\n", active_song_index + 1, active_playlist_files.size());
        } else {
            Serial.println("[Player] Shuffle DISABLED");
        }
        ui_dirty = true;
        return;
    }

    // Transport Action: TOGGLE_PLAY / PLAY_CMD
    // When playing: if selected song differs from playing song, switches to it; otherwise pauses.
    // When not playing: resumes from pause or starts selected song from beginning.
    if (button == TOGGLE_PLAY || button == PLAY_CMD) {
        if (is_playing) {
            if (is_viewing_active_playlist() && selected_song_in_player == active_song_index) {
                paused_song_position = current_file_position;
                stop_playback();
                playback_stopped_by_user = true;
                Serial.printf("[Player] || PAUSE: Paused track %d at position %lu\n", active_song_index + 1, paused_song_position);
            } else {
                if (!current_playlist_files.empty() && selected_song_in_player < (int)current_playlist_files.size()) {
                    active_playlist_files = current_playlist_files;
                    active_playlist_path = viewed_playlist_path;
                    active_song_index = selected_song_in_player;
                    if (active_playlist_path == "FAVOURITES") {
                        is_shuffle_enabled = true;
                        init_shuffle_order(active_song_index);
                    } else {
                        is_shuffle_enabled = false;
                    }
                    playback_stopped_by_user = false;
                    paused_song_position = 0;
                    current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
                    play_song(active_playlist_files[active_song_index], 0);
                    Serial.printf("[Player] > PLAY: Switched to track %d from start: %s\n", active_song_index + 1, active_playlist_files[active_song_index].path.c_str());
                }
            }
        } else {
            playback_stopped_by_user = false;
            if (paused_song_position > 0 && is_viewing_active_playlist() && selected_song_in_player == active_song_index) {
                unsigned long resume_pos = paused_song_position;
                paused_song_position = 0;
                current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
                Serial.printf("[Player] > PLAY: Resuming track %d from position %lu\n", active_song_index + 1, resume_pos);
                play_song(active_playlist_files[active_song_index], resume_pos);
            } else if (!current_playlist_files.empty() && selected_song_in_player < (int)current_playlist_files.size()) {
                active_playlist_files = current_playlist_files;
                active_playlist_path = viewed_playlist_path;
                active_song_index = selected_song_in_player;
                if (active_playlist_path == "FAVOURITES") {
                    is_shuffle_enabled = true;
                    init_shuffle_order(active_song_index);
                } else {
                    is_shuffle_enabled = false;
                }
                paused_song_position = 0;
                current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
                Serial.printf("[Player] > PLAY: Starting track %d from start: %s\n", active_song_index + 1, active_playlist_files[active_song_index].path.c_str());
                play_song(active_playlist_files[active_song_index], 0);
            }
        }
        ui_dirty = true;
        return;
    }

    // Transport Action: PAUSE (Pauses playback and preserves seek position; tapping again resumes)
    if (button == PAUSE_CMD) {
        if (is_playing) {
            paused_song_position = current_file_position;
            stop_playback();
            playback_stopped_by_user = true;
            ui_dirty = true;
            Serial.printf("[Player] || PAUSE: Paused at position %lu\n", paused_song_position);
        } else if (paused_song_position > 0 && !active_playlist_files.empty()) {
            unsigned long resume_pos = paused_song_position;
            paused_song_position = 0;
            playback_stopped_by_user = false;
            Serial.printf("[Player] || PAUSE: Resuming from paused position %lu\n", resume_pos);
            play_song(active_playlist_files[active_song_index], resume_pos);
            ui_dirty = true;
        }
        return;
    }

    if (currentState == BT_DISCOVERY) {
        int total = bt_devices.size();
        switch (button) {
            case UP:
                if (total > 0) {
                    selected_bt_device = (selected_bt_device - 1 + total) % total;
                    calculate_scroll_offset(selected_bt_device, total, bt_discovery_scroll_offset, 8);
                    delete_confirm_pending = false;
                    ui_dirty = true;
                }
                break;
            case DOWN:
                if (total > 0) {
                    selected_bt_device = (selected_bt_device + 1) % total;
                    calculate_scroll_offset(selected_bt_device, total, bt_discovery_scroll_offset, 8);
                    delete_confirm_pending = false;
                    ui_dirty = true;
                }
                break;
            case SELECT:
                if (!bt_devices.empty() && selected_bt_device < bt_devices.size()) {
                    DiscoveredBTDevice selected_device = bt_devices[selected_bt_device];
                    delete_confirm_pending = false;
                    if (is_bt_connected) {
                        currentState = (paused_song_index != -1) ? PLAYER : ARTIST_SELECTION;
                        ui_dirty = true;
                    } else {
                        start_bt_connection(selected_device.address, selected_device.name);
                    }
                }
                break;
            default: break;
        }
    } else if (currentState == ARTIST_SELECTION) {
        int total = artists.size();
        switch (button) {
            case UP:
                if (total > 0) {
                    selected_artist = (selected_artist - 1 + total) % total;
                    calculate_scroll_offset(selected_artist, total, artist_scroll_offset, 8);
                    ui_dirty = true;
                }
                break;
            case DOWN:
                if (total > 0) {
                    selected_artist = (selected_artist + 1) % total;
                    calculate_scroll_offset(selected_artist, total, artist_scroll_offset, 8);
                    ui_dirty = true;
                }
                break;
            case SELECT:
                if (!artists.empty()) {
                    if (selected_artist == 0 && artists[0].equalsIgnoreCase(FAVOURITES_ARTIST_LABEL)) {
                        load_and_play_favourites();
                    } else {
                        if (playlists.empty() || artists[selected_artist] != loaded_playlists_artist) {
                            playlists.clear();
                            loaded_playlists_artist = "";
                            selected_playlist = 0;
                            playlist_scroll_offset = 0;
                        }
                        currentState = PLAYLIST_SELECTION;
                        ui_dirty = true;
                        touch_ignore_until = millis() + 500;
                    }
                }
                break;
            default: break;
        }
    } else if (currentState == PLAYLIST_SELECTION) {
        int total = playlists.size();
        switch (button) {
            case UP:
                if (total > 0) {
                    selected_playlist = (selected_playlist - 1 + total) % total;
                    calculate_scroll_offset(selected_playlist, total, playlist_scroll_offset, 8);
                    ui_dirty = true;
                }
                break;
            case DOWN:
                if (total > 0) {
                    selected_playlist = (selected_playlist + 1) % total;
                    calculate_scroll_offset(selected_playlist, total, playlist_scroll_offset, 8);
                    ui_dirty = true;
                }
                break;
            case SELECT:
                if (total > 0 && selected_playlist < total) {
                    String selected_album = playlists[selected_playlist];
                    String full_path = (selected_album == "[Tracks]")
                        ? (String(MUSIC_ROOT_DIR) + "/" + artists[selected_artist])
                        : (String(MUSIC_ROOT_DIR) + "/" + artists[selected_artist] + "/" + selected_album);
                    scan_songs(full_path);
                    viewed_playlist_path = full_path;
                    viewed_artist_name = (selected_artist < artists.size()) ? artists[selected_artist] : "";
                    viewed_album_name = (selected_album == "[Tracks]") ? "" : selected_album;

                    if (!current_playlist_files.empty()) {
                        currentState = PLAYER;
                        ui_dirty = true;
                        touch_ignore_until = millis() + 500;

                        if (is_playing || (paused_song_position > 0 && !playback_stopped_by_user)) {
                            // Audio is active: DO NOT interrupt playback
                            if (is_viewing_active_playlist()) {
                                selected_song_in_player = active_song_index;
                                calculate_scroll_offset(selected_song_in_player, current_playlist_files.size(), player_scroll_offset, 5);
                            } else {
                                selected_song_in_player = 0;
                                player_scroll_offset = 0;
                            }
                        } else {
                            // Audio is not active: start playback of track 0
                            active_playlist_files = current_playlist_files;
                            active_playlist_path = viewed_playlist_path;
                            active_song_index = 0;
                            selected_song_in_player = 0;
                            player_scroll_offset = 0;
                            paused_song_position = 0;
                            playback_stopped_by_user = false;
                            is_shuffle_enabled = false; // Normal albums default to sequential!
                            current_song_is_favourite = is_song_in_favourites(active_playlist_files[0].path);
                            play_song(active_playlist_files[0], 0);
                        }
                    }
                }
                break;
            default: break;
        }
    } else if (currentState == PLAYER) {
        int total = current_playlist_files.size();
        switch (button) {
            case UP:
            case PREV_TRACK:
                if (total > 0) {
                    if (is_shuffle_enabled && !shuffle_order.empty()) {
                        shuffle_pos = (shuffle_pos - 1 + (int)shuffle_order.size()) % (int)shuffle_order.size();
                        selected_song_in_player = shuffle_order[shuffle_pos];
                    } else {
                        selected_song_in_player = (selected_song_in_player - 1 + total) % total;
                    }
                    calculate_scroll_offset(selected_song_in_player, total, player_scroll_offset, 5);
                    ui_dirty = true;
                    Serial.printf("[Player] |<< Selected track %d of %d: %s\n", selected_song_in_player + 1, total, current_playlist_files[selected_song_in_player].path.c_str());
                }
                break;
            case DOWN:
            case NEXT_TRACK:
                if (total > 0) {
                    if (is_shuffle_enabled && !shuffle_order.empty()) {
                        shuffle_pos = (shuffle_pos + 1) % (int)shuffle_order.size();
                        selected_song_in_player = shuffle_order[shuffle_pos];
                    } else {
                        selected_song_in_player = (selected_song_in_player + 1) % total;
                    }
                    calculate_scroll_offset(selected_song_in_player, total, player_scroll_offset, 5);
                    ui_dirty = true;
                    Serial.printf("[Player] >>| Selected track %d of %d: %s\n", selected_song_in_player + 1, total, current_playlist_files[selected_song_in_player].path.c_str());
                }
                break;
            case SELECT:
                if (total > 0 && selected_song_in_player < total) {
                    active_playlist_files = current_playlist_files;
                    active_playlist_path = viewed_playlist_path;
                    active_song_index = selected_song_in_player;
                    if (active_playlist_path == "FAVOURITES") {
                        is_shuffle_enabled = true;
                        init_shuffle_order(active_song_index);
                    } else {
                        is_shuffle_enabled = false;
                    }
                    playback_stopped_by_user = false;
                    paused_song_position = 0;
                    current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
                    play_song(active_playlist_files[active_song_index], 0);
                    ui_dirty = true;
                    Serial.printf("[Player] SELECT: Playing track %d: %s\n", active_song_index + 1, active_playlist_files[active_song_index].path.c_str());
                }
                break;
            default: break;
        }
    }
}

// =========================================================================
// Background Audio Playback Completion Watcher
// =========================================================================
void handle_audio_playback() {
    if (currentState != PLAYER && currentState != PLAYLIST_SELECTION && currentState != ARTIST_SELECTION) {
        return;
    }
    if (!is_bt_connected || !is_playing) {
        return;
    }

    // Ensure A2DP audio stream is actually streaming when playing (recovers if suspended/idle)
    if (current_audio_stream_state != ESP_A2D_AUDIO_STATE_STARTED) {
        if (millis() - last_a2dp_start_req_ms >= 1500) {
            last_a2dp_start_req_ms = millis();
            Serial.printf("[A2DP] Stream idle while playing (state=%d). Requesting media start...\n", current_audio_stream_state);
            a2dp.ensure_media_started();
        }
    } else {
        last_a2dp_start_req_ms = millis();
    }

    if (!song_finished) {
        return;
    }
    song_finished = false;

    Serial.println("Song finished, advancing to next track.");
    if (active_playlist_files.empty()) {
        is_playing = false;
        return;
    }

    if (is_shuffle_enabled && !shuffle_order.empty()) {
        shuffle_pos++;
        if (shuffle_pos >= (int)shuffle_order.size()) {
            init_shuffle_order(-1); // Reshuffle for a new randomized cycle
        }
        active_song_index = shuffle_order[shuffle_pos];
    } else {
        active_song_index = (active_song_index + 1) % active_playlist_files.size();
    }

    playback_stopped_by_user = false;
    current_song_is_favourite = is_song_in_favourites(active_playlist_files[active_song_index].path);
    play_song(active_playlist_files[active_song_index], 0);

    if (currentState == PLAYER && is_viewing_active_playlist()) {
        selected_song_in_player = active_song_index;
        calculate_scroll_offset(selected_song_in_player, current_playlist_files.size(), player_scroll_offset, 5);
        ui_dirty = true;
    }
}

// =========================================================================
// Bluetooth Callbacks
// =========================================================================
void bt_connection_state_cb(esp_a2d_connection_state_t state, void* ptr) {
    Serial.printf("A2DP connection state: %d\n", state);
    if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        is_bt_connected = true;
        is_connecting = false;
        pending_connect = false;
        if (is_scanning) {
            esp_bt_gap_cancel_discovery();
            is_scanning = false;
        }

        esp_bd_addr_t *last_peer = a2dp.get_last_peer_address();
        if (last_peer != nullptr) {
            bool peer_valid = false;
            for (int i = 0; i < ESP_BD_ADDR_LEN; i++) {
                if ((*last_peer)[i] != 0) { peer_valid = true; break; }
            }
            if (peer_valid) {
                memcpy(target_bt_address, *last_peer, ESP_BD_ADDR_LEN);
            }
        }

        esp_bt_gap_read_remote_name(target_bt_address);
        if (connected_bt_name.length() == 0 || connected_bt_name.indexOf(':') != -1) {
            if (selected_bt_device < bt_devices.size() &&
                bt_devices[selected_bt_device].name.length() > 0 &&
                bt_devices[selected_bt_device].name.indexOf(':') == -1) {
                connected_bt_name = bt_devices[selected_bt_device].name;
            }
        }
    } else if (state == ESP_A2D_CONNECTION_STATE_CONNECTING) {
        is_connecting = true;
        is_bt_connected = false;
    } else {
        if (is_bt_connected || (currentState != BT_DISCOVERY && currentState != BT_CONNECTING)) {
            pending_bt_disconnect = true;
        }
        is_bt_connected = false;
        is_connecting = false;
        current_audio_stream_state = ESP_A2D_AUDIO_STATE_STOPPED;
    }
    ui_dirty = true;
}

void bt_audio_state_cb(esp_a2d_audio_state_t state, void* ptr) {
    current_audio_stream_state = state;
    const char* state_str = (state == ESP_A2D_AUDIO_STATE_STARTED) ? "STARTED" :
                           (state == ESP_A2D_AUDIO_STATE_STOPPED) ? "STOPPED" : "SUSPENDED";
    Serial.printf("[A2DP] Audio stream state: %s (%d)\n", state_str, state);
}

void bt_avrc_passthru_cb(uint8_t key, bool isReleased) {
    if (isReleased) return; // Only process key press, ignore release
    Serial.printf("[AVRC] Passthru key: 0x%02X\n", key);
    switch (key) {
        case ESP_AVRC_PT_CMD_VOL_UP:
            pending_volume_step += 4;
            break;
        case ESP_AVRC_PT_CMD_VOL_DOWN:
            pending_volume_step -= 4;
            break;
        case ESP_AVRC_PT_CMD_MUTE:
            pending_remote_volume = (current_volume > 0) ? 0 : 80;
            break;
        case ESP_AVRC_PT_CMD_PLAY:
            pending_remote_transport = PLAY_CMD;
            break;
        case ESP_AVRC_PT_CMD_PAUSE:
            pending_remote_transport = PAUSE_CMD;
            break;
        case ESP_AVRC_PT_CMD_FORWARD:
            pending_remote_transport = NEXT_TRACK;
            break;
        case ESP_AVRC_PT_CMD_BACKWARD:
            pending_remote_transport = PREV_TRACK;
            break;
        case ESP_AVRC_PT_CMD_STOP:
            pending_remote_transport = STOP;
            break;
        default:
            break;
    }
}

void esp_bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param) {
    switch (event) {
        case ESP_BT_GAP_DISC_RES_EVT:
            get_bt_device_props(param);
            break;
        case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
            if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
                is_scanning = false;
                Serial.println("[BT] Discovery stopped.");
                if (pending_connect) {
                    pending_connect = false;
                    Serial.printf("[BT] Radio ready - connecting to '%s'...\n", pending_connect_name.c_str());
                    vTaskDelay(250 / portTICK_PERIOD_MS);
                    if (!a2dp.connect_to(target_bt_address)) {
                        Serial.println("[BT] a2dp.connect_to returned false");
                        is_connecting = false;
                        currentState = BT_DISCOVERY;
                        ui_dirty = true;
                    }
                } else if (currentState == BT_DISCOVERY && !delete_confirm_pending && millis() >= touch_ignore_until) {
                    attempt_auto_connect();
                }
            }
            break;
        case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
            if (param->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
                String rmt_name = String((char*)param->read_rmt_name.rmt_name);
                rmt_name.trim();
                if (rmt_name.length() > 0) {
                    Serial.printf("[BT] Remote name resolved: '%s'\n", rmt_name.c_str());

                    if (memcmp(param->read_rmt_name.bda, target_bt_address, ESP_BD_ADDR_LEN) == 0 ||
                        connected_bt_name.indexOf(':') != -1 || connected_bt_name.length() == 0) {
                        connected_bt_name = rmt_name;
                    }

                    unsigned long now = millis();
                    for (auto& device : bt_devices) {
                        if (memcmp(device.address, param->read_rmt_name.bda, ESP_BD_ADDR_LEN) == 0) {
                            device.name = rmt_name;
                            device.is_detected = true;
                            device.last_seen = now;
                            break;
                        }
                    }

                    bool saved_updated = false;
                    for (auto& saved : saved_bt_devices) {
                        if (memcmp(saved.address, param->read_rmt_name.bda, ESP_BD_ADDR_LEN) == 0) {
                            if (saved.name != rmt_name) {
                                saved.name = rmt_name;
                                saved_updated = true;
                            }
                            saved.last_seen = now;
                            break;
                        }
                    }
                    if (saved_updated) {
                        save_saved_bt_devices();
                    }
                    ui_dirty = true;
                }
            }
            break;
        default: break;
    }
}

bool load_saved_bt_devices() {
    saved_bt_devices.clear();

    if (audio_mutex != NULL) {
        xSemaphoreTake(audio_mutex, 50 / portTICK_PERIOD_MS);
    }

    File file;
    bool has_devices_file = SD.exists("/data/bt_devices.txt");
    if (has_devices_file) {
        file = SD.open("/data/bt_devices.txt", FILE_READ);
    } else if (SD.exists("/data/bt_address.txt")) {
        file = SD.open("/data/bt_address.txt", FILE_READ);
    }

    if (!file) {
        if (audio_mutex != NULL) xSemaphoreGive(audio_mutex);
        Serial.println("[BT] No saved BT devices found on MicroSD");
        return false;
    }

    if (has_devices_file) {
        while (file.available()) {
            String line = file.readStringUntil('\n');
            line.trim();
            if (line.length() == 0) continue;

            int pipe_idx = line.indexOf('|');
            String addr_str = (pipe_idx != -1) ? line.substring(0, pipe_idx) : line;
            String name_str = (pipe_idx != -1) ? line.substring(pipe_idx + 1) : "";
            addr_str.trim();
            name_str.trim();

            unsigned int b[6];
            if (sscanf(addr_str.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x",
                       &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
                bool is_zero = true;
                for (int i = 0; i < 6; i++) {
                    if (b[i] != 0) is_zero = false;
                }
                if (is_zero) continue;

                SavedBTDevice dev;
                for (int i = 0; i < 6; i++) dev.address[i] = (uint8_t)b[i];
                if (name_str.length() > 0 && name_str.indexOf(':') == -1) {
                    dev.name = name_str;
                } else {
                    dev.name = "";
                }
                saved_bt_devices.push_back(dev);
            }
        }
    } else {
        // Fallback: older single-device format
        String addr_line = file.readStringUntil('\n');
        addr_line.trim();
        String name_line = "";
        if (file.available()) {
            name_line = file.readStringUntil('\n');
            name_line.trim();
        }
        unsigned int b[6];
        if (sscanf(addr_line.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x",
                   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
            SavedBTDevice dev;
            for (int i = 0; i < 6; i++) dev.address[i] = (uint8_t)b[i];
            if (name_line.length() > 0 && name_line.indexOf(':') == -1) {
                dev.name = name_line;
            } else {
                dev.name = "";
            }
            saved_bt_devices.push_back(dev);
        }
    }

    file.close();

    // Clean up legacy single-device file in /data so only /data/bt_devices.txt exists
    if (SD.exists("/data/bt_address.txt")) {
        SD.remove("/data/bt_address.txt");
    }

    if (audio_mutex != NULL) {
        xSemaphoreGive(audio_mutex);
    }

    // If migrated from legacy file, save to new format
    if (!has_devices_file && !saved_bt_devices.empty()) {
        save_saved_bt_devices();
    }

    Serial.printf("[BT] Loaded %d saved BT device(s) from MicroSD\n", saved_bt_devices.size());
    for (size_t i = 0; i < saved_bt_devices.size(); i++) {
        Serial.printf("  [%d] %02x:%02x:%02x:%02x:%02x:%02x - %s\n",
                      i,
                      saved_bt_devices[i].address[0], saved_bt_devices[i].address[1],
                      saved_bt_devices[i].address[2], saved_bt_devices[i].address[3],
                      saved_bt_devices[i].address[4], saved_bt_devices[i].address[5],
                      saved_bt_devices[i].name.c_str());
    }
    return !saved_bt_devices.empty();
}

void save_saved_bt_devices() {
    if (!SD.exists("/data")) {
        SD.mkdir("/data");
    }

    if (audio_mutex != NULL) {
        xSemaphoreTake(audio_mutex, 100 / portTICK_PERIOD_MS);
    }

    File file = SD.open("/data/bt_devices.txt", FILE_WRITE);
    if (file) {
        for (const auto& dev : saved_bt_devices) {
            char addr_str[18];
            sprintf(addr_str, "%02x:%02x:%02x:%02x:%02x:%02x",
                    dev.address[0], dev.address[1], dev.address[2],
                    dev.address[3], dev.address[4], dev.address[5]);
            file.printf("%s|%s\n", addr_str, dev.name.c_str());
        }
        file.close();
        Serial.printf("[SD] Saved %d BT device(s) to /data/bt_devices.txt\n", saved_bt_devices.size());
    } else {
        Serial.println("[SD] Failed to open /data/bt_devices.txt for writing");
    }

    // Delete legacy single-device file in /data so it never lingers or confuses users
    if (SD.exists("/data/bt_address.txt")) {
        SD.remove("/data/bt_address.txt");
    }

    if (audio_mutex != NULL) {
        xSemaphoreGive(audio_mutex);
    }
}

void add_or_update_saved_device(const esp_bd_addr_t addr, const String &name) {
    bool is_zero = true;
    for (int i = 0; i < ESP_BD_ADDR_LEN; i++) {
        if (addr[i] != 0) { is_zero = false; break; }
    }
    if (is_zero) {
        return;
    }

    int existing_idx = -1;
    for (size_t i = 0; i < saved_bt_devices.size(); i++) {
        if (memcmp(saved_bt_devices[i].address, addr, ESP_BD_ADDR_LEN) == 0) {
            existing_idx = i;
            break;
        }
    }

    SavedBTDevice dev;
    memcpy(dev.address, addr, ESP_BD_ADDR_LEN);
    dev.name = name;
    dev.last_seen = millis();

    if (existing_idx != -1) {
        if (dev.name.length() == 0 || dev.name.indexOf(':') != -1) {
            if (saved_bt_devices[existing_idx].name.length() > 0 &&
                saved_bt_devices[existing_idx].name.indexOf(':') == -1) {
                dev.name = saved_bt_devices[existing_idx].name;
            }
        }
        if (saved_bt_devices[existing_idx].last_seen > 0) {
            dev.last_seen = saved_bt_devices[existing_idx].last_seen;
        }
        saved_bt_devices.erase(saved_bt_devices.begin() + existing_idx);
    }

    saved_bt_devices.insert(saved_bt_devices.begin(), dev);

    while (saved_bt_devices.size() > 10) {
        saved_bt_devices.pop_back();
    }

    save_saved_bt_devices();
}

void reset_bt_discovery_list() {
    std::vector<DiscoveredBTDevice> recent_unsaved;
    unsigned long now = millis();
    for (const auto& dev : bt_devices) {
        if (!dev.is_saved && dev.last_seen > 0 && (now - dev.last_seen < 25000)) {
            recent_unsaved.push_back(dev);
        }
    }

    bt_devices.clear();
    for (const auto& saved : saved_bt_devices) {
        DiscoveredBTDevice dev;
        if (saved.name.length() > 0 && saved.name.indexOf(':') == -1) {
            dev.name = saved.name;
        } else {
            char addr_str[18];
            sprintf(addr_str, "%02x:%02x:%02x:%02x:%02x:%02x",
                    saved.address[0], saved.address[1], saved.address[2],
                    saved.address[3], saved.address[4], saved.address[5]);
            dev.name = "Speaker (" + String(addr_str).substring(12) + ")";
            esp_bt_gap_read_remote_name((uint8_t*)saved.address);
        }
        memcpy(dev.address, saved.address, ESP_BD_ADDR_LEN);
        dev.is_saved = true;
        dev.last_seen = saved.last_seen;
        bool is_conn = (is_bt_connected && memcmp(saved.address, target_bt_address, ESP_BD_ADDR_LEN) == 0);
        dev.is_detected = is_conn || (saved.last_seen > 0 && (now - saved.last_seen < 25000));
        bt_devices.push_back(dev);
    }

    for (const auto& unsaved : recent_unsaved) {
        bool already_added = false;
        for (const auto& d : bt_devices) {
            if (memcmp(d.address, unsaved.address, ESP_BD_ADDR_LEN) == 0) {
                already_added = true;
                break;
            }
        }
        if (!already_added) {
            DiscoveredBTDevice dev = unsaved;
            dev.is_saved = false;
            dev.is_detected = (dev.last_seen > 0 && (now - dev.last_seen < 25000));
            bt_devices.push_back(dev);
        }
    }

    if (selected_bt_device >= (int)bt_devices.size()) {
        selected_bt_device = bt_devices.empty() ? 0 : (int)bt_devices.size() - 1;
    }
    calculate_scroll_offset(selected_bt_device, bt_devices.size(), bt_discovery_scroll_offset, 8);
}

void handle_bt_delete_button() {
    if (currentState != BT_DISCOVERY) return;
    if (bt_devices.empty() || selected_bt_device >= bt_devices.size()) return;

    if (!bt_devices[selected_bt_device].is_saved) {
        Serial.println("[BT] Cannot delete unsaved device");
        return;
    }

    unsigned long now = millis();
    if (delete_confirm_pending && (now < delete_confirm_until) && (selected_bt_device == delete_confirm_target_index)) {
        delete_confirm_pending = false;

        esp_bd_addr_t del_addr;
        memcpy(del_addr, bt_devices[selected_bt_device].address, ESP_BD_ADDR_LEN);
        String del_name = bt_devices[selected_bt_device].name;

        for (auto it = saved_bt_devices.begin(); it != saved_bt_devices.end(); ++it) {
            if (memcmp(it->address, del_addr, ESP_BD_ADDR_LEN) == 0) {
                saved_bt_devices.erase(it);
                break;
            }
        }
        save_saved_bt_devices();
        a2dp.clean_last_connection();
        if (is_bt_connected && memcmp(del_addr, target_bt_address, ESP_BD_ADDR_LEN) == 0) {
            a2dp.disconnect();
        }

        reset_bt_discovery_list();
        if (selected_bt_device >= (int)bt_devices.size()) {
            selected_bt_device = bt_devices.empty() ? 0 : (int)bt_devices.size() - 1;
        }
        calculate_scroll_offset(selected_bt_device, bt_devices.size(), bt_discovery_scroll_offset, 8);
        ui_dirty = true;
        Serial.printf("[BT] Successfully deleted saved device: %s\n", del_name.c_str());
    } else {
        delete_confirm_pending = true;
        delete_confirm_until = now + 4000;
        delete_confirm_target_index = selected_bt_device;
        ui_dirty = true;
        Serial.printf("[BT] Delete requested for '%s' - press SURE? to confirm\n",
                      bt_devices[selected_bt_device].name.c_str());
    }
}

void get_bt_device_props(esp_bt_gap_cb_param_t *param) {
    char bda_str[18];
    sprintf(bda_str, "%02x:%02x:%02x:%02x:%02x:%02x",
            param->disc_res.bda[0], param->disc_res.bda[1], param->disc_res.bda[2],
            param->disc_res.bda[3], param->disc_res.bda[4], param->disc_res.bda[5]);

    String discovered_name = "";
    for (int i = 0; i < param->disc_res.num_prop; i++) {
        if (param->disc_res.prop[i].type == ESP_BT_GAP_DEV_PROP_BDNAME) {
            discovered_name = String((char *)param->disc_res.prop[i].val);
            discovered_name.trim();
            break;
        }
    }

    unsigned long now = millis();
    // Check if this device is already in bt_devices
    for (auto& dev : bt_devices) {
        if (memcmp(dev.address, param->disc_res.bda, ESP_BD_ADDR_LEN) == 0) {
            if (!dev.is_detected) {
                dev.is_detected = true;
                dev.first_detected_ms = now;
                ui_dirty = true;
            }
            dev.last_seen = now;
            for (auto& saved : saved_bt_devices) {
                if (memcmp(saved.address, dev.address, ESP_BD_ADDR_LEN) == 0) {
                    saved.last_seen = now;
                    break;
                }
            }
            if (discovered_name.length() > 0 && (dev.name.indexOf(':') != -1 || dev.name.startsWith("Speaker (") || dev.name.length() == 0)) {
                dev.name = discovered_name;
                for (auto& saved : saved_bt_devices) {
                    if (memcmp(saved.address, dev.address, ESP_BD_ADDR_LEN) == 0) {
                        saved.name = discovered_name;
                        save_saved_bt_devices();
                        break;
                    }
                }
                if (is_bt_connected && (connected_bt_name.indexOf(':') != -1 || connected_bt_name.length() == 0)) {
                    connected_bt_name = discovered_name;
                }
                ui_dirty = true;
            }

            // Only auto-connect to an in-range saved speaker if we are waiting in BT_DISCOVERY
            // and the device has been in range/detected for at least 1000ms so the speaker's A2DP stack has stabilized
            if (dev.is_saved && !is_connecting && !pending_connect && !is_bt_connected && currentState == BT_DISCOVERY && !delete_confirm_pending && millis() >= touch_ignore_until) {
                bool is_top_saved = (saved_bt_devices.size() > 0 && memcmp(saved_bt_devices[0].address, dev.address, ESP_BD_ADDR_LEN) == 0);
                bool top_saved_in_range = (saved_bt_devices.size() > 0 && saved_bt_devices[0].last_seen > 0 && (now - saved_bt_devices[0].last_seen < 25000));
                if (is_top_saved || !top_saved_in_range) {
                    if (dev.first_detected_ms > 0 && (now - dev.first_detected_ms >= 1000)) {
                        Serial.printf("[BT] In-range saved speaker '%s' stabilized (%lums). Auto-connecting...\n", dev.name.c_str(), now - dev.first_detected_ms);
                        start_bt_connection(dev.address, dev.name);
                        return;
                    }
                }
            }
            return;
        }
    }

    DiscoveredBTDevice new_device;
    memcpy(new_device.address, param->disc_res.bda, ESP_BD_ADDR_LEN);
    new_device.is_saved = false;
    new_device.is_detected = true;
    new_device.last_seen = now;
    new_device.first_detected_ms = now;
    if (discovered_name.length() > 0) {
        new_device.name = discovered_name;
    } else {
        new_device.name = String(bda_str);
        esp_bt_gap_read_remote_name(param->disc_res.bda);
    }
    bt_devices.push_back(new_device);
    ui_dirty = true;

    // Check if this newly discovered device is ANY of our saved devices
    for (size_t s = 0; s < saved_bt_devices.size(); s++) {
        if (memcmp(param->disc_res.bda, saved_bt_devices[s].address, ESP_BD_ADDR_LEN) == 0) {
            String best_name = (saved_bt_devices[s].name.length() > 0 && saved_bt_devices[s].name.indexOf(':') == -1)
                                ? saved_bt_devices[s].name : new_device.name;
            if (best_name.indexOf(':') == -1 && (saved_bt_devices[s].name.indexOf(':') != -1 || saved_bt_devices[s].name.length() == 0)) {
                saved_bt_devices[s].name = best_name;
                save_saved_bt_devices();
            }
            // Will auto-connect when stabilized or on discovery completion
        }
    }
}

void start_bt_connection(const esp_bd_addr_t addr, const String &name) {
    if (is_bt_connected) return;

    memcpy(target_bt_address, addr, ESP_BD_ADDR_LEN);
    pending_connect_name = (name.length() > 0 && name.indexOf(':') == -1) ? name : "Speaker";
    connected_bt_name = pending_connect_name;
    pending_connect = true;
    is_connecting = true;
    currentState = BT_CONNECTING;
    connection_start_time = millis();
    ui_dirty = true;

    if (is_scanning) {
        Serial.printf("[BT] Discovery active - canceling discovery before connecting to '%s'...\n", pending_connect_name.c_str());
        esp_bt_gap_cancel_discovery();
        // The actual a2dp.connect_to() will be triggered in ESP_BT_GAP_DISCOVERY_STOPPED!
    } else {
        Serial.printf("[BT] Discovery idle - connecting directly to '%s'...\n", pending_connect_name.c_str());
        pending_connect = false;
        vTaskDelay(200 / portTICK_PERIOD_MS);
        if (!a2dp.connect_to(target_bt_address)) {
            Serial.println("[BT] a2dp.connect_to returned false");
            is_connecting = false;
            currentState = BT_DISCOVERY;
            ui_dirty = true;
        }
    }
}

bool attempt_auto_connect() {
    if (is_connecting || pending_connect || is_bt_connected) return false;

    if (saved_bt_devices.empty()) {
        return false;
    }

    // Only auto-connect to a saved device if it has actually been detected in range!
    int target_idx = -1;
    unsigned long now = millis();
    for (size_t s = 0; s < saved_bt_devices.size(); s++) {
        if (saved_bt_devices[s].last_seen > 0 && (now - saved_bt_devices[s].last_seen < 25000)) {
            target_idx = s;
            break;
        }
    }

    if (target_idx == -1) {
        // No saved device is in range / detected. Do not attempt connection!
        return false;
    }

    SavedBTDevice target = saved_bt_devices[target_idx];
    start_bt_connection(target.address, target.name.length() > 0 ? target.name : "Speaker");
    return true;
}

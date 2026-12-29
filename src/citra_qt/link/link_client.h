// Copyright Azahar-Link contributors
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// 3DS Link: a real (modded) 3DS running the 3DS-Link app is the controller for
// Azahar: its buttons, circle pad, C-stick and touch screen go to the game, and
// the game's bottom screen is shown on the 3DS.
//
// One global client. A worker thread keeps the TCP control connection and the
// UDP input stream alive and hands every input packet to the HID service; a
// second thread sends the bottom screen. Nothing here blocks the emulation.
// The protocol is shared with the 3DS app and melonDS-Link (LinkProto.h).

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <functional>
#include <vector>

#include "citra_qt/link/LinkProto.h"
#include "citra_qt/link/link_h264.h"

namespace Link {

enum class State {
    Disconnected,
    Connecting,
    Connected,
};

/// Kinds of messages; each can be switched off (3DS Link > Messages in Azahar), errors
/// always show - the same kinds as in melonDS-Link
enum class Note {
    Always = 0,
    Connection, // connected / lost
    Save,       // save written to / loaded from the 3DS
    Pause,      // game paused / continues
    Battery,    // battery low
    Screenshot, // a screenshot from the 3DS menu saved
};
bool NoteShown(Note n);
void SetNoteShown(Note n, bool shown);

class Client {
public:
    Client();
    ~Client();

    /// Starts connecting in the background (returns at once). Keeps reconnecting
    /// until Disconnect, e.g. after the 3DS was closed and opened again.
    /// `others`: the saved 3DS - while `host` does not answer, the next one of them is tried
    /// (every 3 tries)
    void Connect(const std::string& host, const std::vector<std::string>& others = {});
    void Disconnect();

    State GetState() const {
        return state.load();
    }
    std::string GetHost();

    /// Messages for the user (connected, lost, ...), oldest first.
    bool PopMessage(std::string& msg);
    /// why the 3DS may not answer while connecting (empty: nothing known)
    std::string ConnectHint();

    /// State of the console (kept after the connection is gone).
    struct ConsoleState {
        bool known = false;
        int battery = -1; // percent, -1 = unknown
        int wifi = -1;    // 0..3, -1 = unknown
        bool charging = false;
        bool lid_closed = false;
    };
    // the 3DS Link menu is open and its setting says: pause the game (LINK_INPUT_MENU)
    bool MenuPause() const {
        return menu_pause.load();
    }
    /// The 3DS has told its state (lid, menu) since this connection began.
    bool StateKnown() const {
        return state_known.load();
    }
    /// fast forward from the 3DS: 0 off, 1 on, 2 on without sound
    int FastForward() const {
        const int w = turbo_want.load();
        return (w & 1) == 0 ? 0 : (w & 2) != 0 ? 2 : 1;
    }
    ConsoleState GetConsoleState();

    /// Name of the running game (empty = none), shown in the 3DS app.
    void SetGameName(const std::string& name);

    /// Azahar's game list for the 3DS tab of the app ("title id TAB path TAB name" lines);
    /// sent whenever it changes and on every connect.
    void SetLibrary(const std::string& text);
    /// A game picked on the 3DS (its path in Azahar's game list); true once per pick.
    bool TakeLaunchRequest(std::string& path);
    /// The 3DS asked to end the running game; true once.
    bool TakeStopRequest() {
        return stop_game_wanted.exchange(false);
    }
    /// The 3DS asked for the game list again (Y); true once.
    bool TakeLibraryRequest() {
        return library_wanted.exchange(false);
    }
    /// Send the game list again even if it did not change.
    void ResendLibrary() {
        library_dirty = true;
    }
    /// A question on the 3DS (lines, the last two are the labels for A and B); the answer
    /// comes with TakeAnswer (0 = A, 1 = B). Blocking request, call it from a worker.
    bool Ask(uint32_t id, const std::string& text);
    void CancelAsk(uint32_t id);
    bool TakeAnswer(uint32_t id, int& choice);
    /// A text in the status line of the 3DS app.
    bool SetStatusText(const std::string& text);
    /// The list of save backups for the 3DS (ROM path, then one line per backup).
    bool SendBackupList(uint32_t token, const std::string& text);
    /// A message for the status bar of Azahar (from any thread).
    void NotifyUser(const std::string& msg, Note kind = Note::Always) {
        PushMessage(msg, kind);
    }
    /// The 3DS asks for a screenshot (LINK_SHOT_*); true once.
    bool TakeScreenshotRequest(int& mode) {
        const int m = screenshot_wanted.exchange(-1);
        if (m < 0) {
            return false;
        }
        mode = m;
        return true;
    }
    /// The player is back in the game on the 3DS (after it was gone); true once.
    bool TakeResumeRequest() {
        return resume_wanted.exchange(false);
    }
    /// Settings the 3DS app needs (LINK_OPT_*): sent now and on every connect.
    void SetOptions(uint32_t opts);
    /// The time jump of the game clock (seconds), shown on the 3DS.
    void SetTimeJump(int64_t seconds);
    /// Counts the connections (things to do once per connection).
    uint32_t ConnectionCount() const {
        return connection_count.load();
    }
    /// The 3DS asks for the save backups of a game (its path in the game list); once.
    bool TakeBackupListRequest(std::string& path);
    /// The 3DS wants a backup back: path, index in the list sent with `token`; once.
    bool TakeRestoreRequest(std::string& path, int& index, uint32_t& token);

    /// The game ended (also right before another one starts): the picture thread forgets its
    /// last picture, so it never sends it again (a key frame asked for while the next game
    /// loads went out with the old game's picture).
    void GameEnded() {
        video_game_ended = true;
    }

    /// A pick from the 3DS did not start a game (cancelled or failed): the 3DS stops waiting.
    void LaunchFailed() {
        launch_failed = true;
        session_dirty = true;
    }

    /// Settings (3DS Link > Settings): what happens on every connect.
    std::atomic<bool> option_miis{true};       // take the Miis of the 3DS
    /// "Look for the 3DS on the network when it does not answer" (off by default)
    std::atomic<bool> option_find{false};
    /// the 3DS was found at another address (called from the worker thread)
    std::function<void(const std::string& host, const std::string& console)> on_host_found;
    /// addresses the user connected to before (newest first): a found 3DS among them wins
    void SetKnownHosts(const std::vector<std::string>& hosts,
                       const std::vector<std::string>& consoles) {
        std::scoped_lock lock{host_mutex};
        known_hosts = hosts;
        known_consoles = consoles;
    }
    std::atomic<bool> option_system_data{true}; // take missing system data from the 3DS
    std::atomic<bool> option_tile20{false};     // tiles: 20 a second for 30 fps games too
    std::atomic<bool> option_h264{true};        // bottom screen as H.264 on a New 3DS
    /// with the top screen on the 3DS: 0 sharper, 1 balanced (default), 2 smoother
    std::atomic<int> top_quality{1};
    std::atomic<int> wifi_prio{0}; // picture's WiFi class: 0 video, 1 background, 2 normal

    /// Copies the Mii database (Mii Maker) of the 3DS into Azahar now. It also happens
    /// on every connect; Azahar's own database is kept once as CFL_DB.dat.before-3ds-link.
    void RequestMiiSync() {
        mii_sync_wanted = true;
    }

    /// The clock of the 3DS (as its games see it) minus the PC's UTC time, in seconds;
    /// true once after every connect.
    bool TakeConsoleClock(int64_t& delta_seconds) {
        if (!clock_new.exchange(false)) {
            return false;
        }
        delta_seconds = clock_delta.load();
        return true;
    }

    /// The user time offset of the 3DS (config block 0x30001); false with an older app.
    bool UserTimeOffset(uint64_t& offset) const {
        offset = clock_user_offset.load();
        return clock_has_user_offset.load();
    }

    // --- 3DS file system archives (saves, extdata, system data) ---
    // Blocking: call them from a worker thread, never from the UI. They return false if the
    // connection failed; `status` then holds nothing useful, otherwise a LinkStatus.
    struct DirEntry {
        std::string name;
        bool is_dir = false;
        uint64_t size = 0;
        uint64_t hash = 0; // with_hash: FNV-1a 64 of the file
    };
    /// The 3DS keeps one archive open at a time: opening another one throws a save away that is
    /// written but not committed yet. Held for a whole write, and by everything else that opens
    /// archives beside it (Miis, system data).
    std::mutex arc_session;
    /// with_hash: also the hash of every file (the 3DS reads them for it); an older app
    /// answers BADCMD then.
    bool ArcList(const LinkArchiveReq& archive, const std::string& dir,
                 std::vector<DirEntry>& entries, uint16_t& status, bool with_hash = false);
    bool ArcRead(const LinkArchiveReq& archive, const std::string& path,
                 std::vector<uint8_t>& data, uint16_t& status);
    bool ArcInfo(const LinkArchiveReq& archive, LinkFormatInfo& info, uint16_t& status);
    /// Writes a whole file (in pieces); create: make it anew with this size.
    bool ArcWrite(const LinkArchiveReq& archive, const std::string& path,
                  const std::vector<uint8_t>& data, bool create, uint16_t& status);
    /// Simple archive commands without data (ARCDELETE, ARCMKDIR, ARCCOMMIT).
    bool ArcSimple(uint16_t cmd, const LinkArchiveReq& archive, const std::string& path,
                   uint16_t& status);
    /// Part of a file (one request, at most LINK_ARCZ_MAX_CHUNK bytes).
    bool ArcReadPart(const LinkArchiveReq& archive, const std::string& path, uint32_t offset,
                     uint32_t length, std::vector<uint8_t>& data, uint16_t& status);
    /// The RomFS (level 3) of a system data archive, as the 3DS's own file system reads it.
    bool ReadSystemRomfs(uint64_t title_id, std::vector<uint8_t>& data, uint16_t& status);
    /// Size and FNV-1a 64 of a whole file (false + status BADCMD: the app is too old).
    bool ArcHash(const LinkArchiveReq& archive, const std::string& path, uint64_t& size,
                 uint64_t& hash, uint16_t& status);
    /// The 3DS result code of the last archive call that failed (0 = none sent).
    uint32_t LastArcResult() const {
        return last_arc_result.load();
    }
    /// The file the last archive call failed on (newer 3DS apps send it), or empty.
    std::string LastArcName() const {
        std::scoped_lock lock{last_arc_mutex};
        return last_arc_name;
    }
    /// Title ids installed on the SD card and on the game card.
    bool Titles(std::vector<uint64_t>& sd, std::vector<uint64_t>& card, uint16_t& status);
    /// The installed version of a title on the 3DS's SD card: 1 = `version` set, 0 = not
    /// installed there, -1 = unknown (no answer, older app)
    int TitleVersion(uint64_t title_id, uint16_t& version);
    /// any request (the play time exchange uses the SD card commands); timeout_ms: how long
    /// to wait for the answer (0: as for that command)
    bool Raw(uint16_t cmd, const std::vector<uint8_t>& in, uint16_t& status,
             std::vector<uint8_t>& out, int timeout_ms = 0) {
        return Request(cmd, in.data(), static_cast<uint32_t>(in.size()), status, &out,
                       timeout_ms);
    }

    /// The user turned the picture on the 3DS off (setting in the 3DS app).
    bool VideoWanted() const {
        return video_wanted.load();
    }

private:
    void Worker(std::string host);
    void VideoWorker();
    bool Request(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                 std::vector<uint8_t>* out = nullptr, int timeout_ms = 0);
    int TryRequest(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                   std::vector<uint8_t>* out = nullptr);
    bool RequestLocked(uint16_t cmd, const void* payload, uint32_t len, uint16_t& status,
                       std::vector<uint8_t>* out, int timeout_ms = 0);
    /// a write to a save the 3DS must never get (see link_client.cpp): refused here
    static bool WriteForbidden(uint16_t cmd, const LinkArchiveReq& archive);
    int PollEvents();
    void PushMessage(const std::string& msg, Note kind = Note::Always);
    std::atomic<bool> resume_wanted{false};
    std::atomic<int> screenshot_wanted{-1}; // LINK_SHOT_* asked for by the 3DS
    std::atomic<uint32_t> options{0};          // LINK_OPT_* (sent on every connect)
    std::atomic<int64_t> time_jump{0};         // seconds (LinkOptionsExt)
    bool busy_told = false;     // "another Azahar is connected" said once
    bool timejump_told = false;                // "time jump active on the 3DS" said once
    std::vector<uint8_t> OptionsPayload() const;
    std::atomic<bool> options_dirty{false}; // options or time jump changed: the worker sends them
    std::atomic<uint32_t> connection_count{0};
    void CloseSockets();
    /// Ends the TCP connection at once (a request waiting for an answer returns): from any
    /// thread, without req_mutex. The socket itself is closed in CloseSockets.
    void ShutdownTcp();
    void UpdateCapture();

    // video
    void ProcessAcks();
    void TileSlower();
    bool TileDivFits(int d) const;
    bool TilesPending() const;
    bool NoteQueueSuspect(bool behind);
    size_t TilesNotExact() const;
    double tile_content_gap = 2;      // tiles: frames between the game's pictures, lately
    void TilePace();
    int tile_div = 2;                 // tiles: a picture every tile_div-th Azahar frame
    bool tile_held = false;           // tiles: a new picture waits for its turn
    uint64_t tile_last_emu = 0, tile_sent_emu = 0, tile_send_emu = 0;
    double tile_frame_bytes = 0;      // tiles: bytes per picture lately
    double tile_frame_packets = 0;    // ... packets (with the parity)
    int queue_suspect = 0;            // pictures in a row with many packets unconfirmed
    int64_t last_loss_ms = 0;         // a picture packet was last counted as lost
    int64_t tile_room_since = 0;
    void NoteAckDelay(int64_t delay, int64_t now);
    int64_t QueueDelay() const;
    // receipts: delay of each packet until confirmed (for spotting a queue in the WiFi)
    int64_t ack_min_cur = 1000, ack_min_prev = 1000, ack_min_since = 0;
    double ack_delay_recent = 0;
    int64_t queue_cut_ms = 0;
    int32_t acks_behind = 0;          // packets sent but not yet confirmed
    double tiles_rate_actual = 0;     // tiles: bytes per second that really go out
    int64_t tiles_rate_last_ms = 0;
    std::atomic<bool> queue_squeeze{false};
    int64_t stats_ack_delay_sum = 0, stats_ack_delay_n = 0, stats_ack_delay_max = 0, stats_queue_cuts = 0;
    void SendTiles(const std::vector<uint16_t>& frame, uint32_t mode);
    void PackTilePackets(std::vector<std::vector<uint8_t>>& packets,
                         std::vector<std::vector<uint16_t>>& packet_tiles);
    void SendH264(const std::vector<uint16_t>& frame, uint32_t mode);
    void H264SendLoop();
    /// H.264 packets the 3DS asks for again (LINK_VIDCAP_NACK), from the input thread: picks
    /// the ones still kept and not just sent again (adds copies to `out`) and notes them for
    /// ProcessAcks. Sending is left to the caller, after the buttons of the same moment
    void PickResends(const LinkVideoNack& nk, std::vector<std::vector<uint8_t>>& out);
    void SendResends(const std::vector<std::vector<uint8_t>>& out);
    void ProbeStall(int64_t now);
    void KeepForResend(const std::vector<uint8_t>& pk); // sender thread, for each packet sent
    void StopH264Sender();
    void VideoStats(int64_t now);
    void CalibrateColors();
    void LogRoundTrip(const std::vector<uint8_t>& out);
    bool StatsReply(std::vector<uint8_t>& out);
    void LogAzaharSettings();
    std::string last_settings_line;
    std::future<std::vector<uint8_t>> stats_future;
    static std::string MarkQos(intptr_t sock, const void* to_sockaddr_in, bool voice,
                               bool background);
    H264Encoder h264;
    std::atomic<bool> h264_capable{false}; // the picture goes as H.264 now
    std::atomic<bool> h264_supported{false}; // the 3DS decodes H.264, we can encode it
    std::atomic<bool> h264_failed{false};    // it did not work this connection: tiles
    std::atomic<bool> h264_force_key{false};
    std::atomic<bool> h264_key_wanted{false}; // the 3DS asks for a key frame (input packets)
    int64_t h264_key_ms = 0;        // when the last key frame went out
    // why key frames went (for the log): the 3DS asked; the receipts showed a data packet it
    // could not rebuild and it did not ask; the picture stood still after a loss; a new
    // encoder (and the second key frame after it); anything else
    static constexpr uint32_t kKeyAsked = 1, kKeyReceipts = 2, kKeyStill = 4, kKeyEncoder = 8;
    std::atomic<uint32_t> h264_key_why{0};
    uint64_t stats_keys_by[5] = {}; // asked, receipts, still picture, new encoder, other
    // when the receipts first showed a data packet the 3DS could not rebuild since the last
    // key frame (0: none). The 3DS asks for a key frame itself (LINK_INPUT_NEEDKEY in every
    // input packet until one came): the receipts only stand in if no request came in 150 ms
    int64_t h264_unrepaired_ms = 0;
    // H.264 packets lost (10 s): data (by where in its frame: first, middle, last third) and
    // parity (losing parity breaks nothing)
    uint64_t stats_lost_data = 0, stats_lost_parity = 0, stats_lost_pos[3] = {};
    // R, G, B -> Y, U, V for the encoder: BT.601 TV range (Y 16..235, U/V 16..240) - the
    // 3DS decoder turns it back with 1.164 (Y - 16) + 1.596 (V - 128) ... (measured: with
    // full range everything came out ~16 % brighter, the light parts cut off)
    float color_matrix[3][4] = {{0.256788f, 0.504129f, 0.097906f, 16.0f},
                                {-0.148223f, -0.290993f, 0.439216f, 128.0f},
                                {0.439216f, -0.367788f, -0.071427f, 128.0f}};
    // 0 measure and correct, 1 only check (log the difference), 2 done. Starts at 1: the
    // conversion is known now; the check stays for the log
    int calib_state = 1;
    int calib_tries = 0;
    int64_t calib_last_ms = 0;
    uint32_t h264_last_made = 0;    // the time stamp of the newest picture sent
    uint64_t h264_emu_frame = 0;
    uint64_t h264_prev_emu_frame = 0;
    uint32_t stats_src_gaps[4] = {}; // frames between changed pictures (1, 2, 3, 4-6)       // the emulated frame of the newest picture
    std::atomic<int64_t> busy_ms{0}; // last request other than polling (save transfers)
    bool h264_rs = false;           // the 3DS repairs with Reed-Solomon parity
    bool tile_rs = false;           // tiles: the 3DS repairs with parity too
    bool tile_ts = false;           // tiles: the 3DS paces them by their time stamps
    std::atomic<bool> echo_ok{false}; // the 3DS measures the input round trip
    bool tile_lz4 = false;            // tiles: the 3DS unpacks LZ4 packets
    bool tile_lz4x = false;           // ... with the packed size in the packet (MDFX)
    bool top_ok = false;              // the 3DS can show the top screen (H.264, LINK_VIDCAP_TOP)
    bool tile_top = false;            // ... as tiles too (LINK_VIDCAP_TILE_TOP)
    bool tile_bc1 = false;            // tiles: half-size previews as BC1 (LINK_VIDCAP_TILE_BC1)
    uint32_t h264_key_seq = 0;        // the first packet of the last key frame
    int64_t h264_boost_until = 0;     // more repair packets until then
    uint32_t h264_mode = 0;           // the encoder is open for this picture (LinkCapture::Mode*)
    // H.264: the packets of a frame go out (paced) from their own thread while the next
    // frame is converted and encoded. One frame may wait while one goes out.
    std::thread h264_send_thread;
    std::mutex h264_send_mutex;
    std::condition_variable h264_send_cv;
    std::vector<std::vector<uint8_t>> h264_send_job;
    uint8_t h264_send_to[16] = {};
    double h264_send_pace = 3.0e6;
    bool h264_send_has_job = false, h264_send_quit = false;
    std::atomic<bool> h264_send_abort{false};
    int64_t h264_send_end_us = 0;     // when the frames handed over will all be out (estimate)
    // H.264 packets sent again when the 3DS asks (LINK_VIDCAP_NACK): the last ones that went
    // out, with their bytes (written by the sender thread, read by the input thread)
    static constexpr uint32_t kResendRing = 512; // ~2 s of pictures (slot = seq % size)
    struct ResendSlot {
        bool valid = false;
        uint32_t seq = 0, frame = 0;
        int64_t sent_ms = 0;   // when it first went out
        int64_t resent_ms = 0; // when it last went again (0: never)
        uint8_t resends = 0;
        uint16_t len = 0;
        std::array<uint8_t, LINK_FRAME_MAX_BYTES> bytes{};
    };
    std::mutex resend_mutex;
    std::vector<ResendSlot> resend_ring;      // (resend_mutex) kResendRing slots once used
    int64_t resend_window_ms = 0;             // (resend_mutex) the limit: packets per 100 ms
    uint32_t resend_window_n = 0;
    // seqs sent again: their receipt is waited for instead of counting them lost at once
    // (nack_mutex, its own: the input thread notes them before the buttons of the same
    // moment, and must never wait for ProcessAcks, which holds video_mutex a while)
    std::mutex nack_mutex;
    static constexpr uint32_t kNackRing = 1024;
    std::array<uint32_t, kNackRing> nacked_seq{};
    std::array<int64_t, kNackRing> nacked_ms{};
    std::atomic<bool> nack_3ds{false}; // the 3DS asks for lost packets (LINK_VIDCAP_NACK)
    // statistics (10 s): requests, packets asked for, sent again, no longer kept (or too
    // old), held back by the limit; of those sent again confirmed / still lost
    std::atomic<uint32_t> stats_nacks{0}, stats_nack_seqs{0}, stats_resent{0}, stats_resent_old{0},
        stats_resent_limited{0};
    // packets asked for that were not needed: confirmed already, or (the rest of a frame) sent
    // too recently for the 3DS to have missed them
    std::atomic<uint32_t> stats_resent_unneeded{0};
    // the quickest receipt lately (ms, about the round trip; 0: none yet) - for the input thread
    std::atomic<int64_t> resend_rtt_ms{0};
    uint64_t stats_resent_ok = 0, stats_resent_lost = 0;
    // statistics (every 10 s): ms making the YUV picture, encoding, waiting for the sender
    double stats_conv_ms = 0, stats_enc_ms = 0, stats_wait_ms = 0, stats_enc_max_ms = 0;
    // the colours for the YUV picture, per RGB565 value (made anew when color_matrix changes)
    std::vector<uint8_t> yuv_lut_y;
    std::vector<int32_t> yuv_lut_u, yuv_lut_v;
    float yuv_lut_matrix[3][4] = {};
    int32_t yuv_lut_k13 = 0, yuv_lut_k23 = 0;
    int h264_profile = -1;            // ... with this top_quality
    // the top screen at 30 instead of 60 pictures a second while the WiFi does not keep up
    bool h264_half = false;
    uint64_t h264_sent_emu = 0;       // the emulated frame of the last picture sent
    int64_t half_window_ms = 0, half_since_ms = 0, half_hold_ms = 10'000, full_since_ms = 0;
    uint32_t half_received = 0, half_lost = 0, half_good_windows = 0;
    uint64_t half_key_asks = 0;
    double lz4_ratio = 0.65;          // tiles: packed size / raw size, recently
    int64_t tiles_sent_ms = 0;        // tiles: when the last frame went out
    uint64_t watch_received = 0, watch_lost = 0; // for spotting stuck receipts
    intptr_t echo_sock = -1;          // the echo goes out with the top WiFi priority
    std::atomic<uint32_t> emu_clock_off{0}; // our clock - the newest picture's time stamp
    size_t stats_cmp_raw = 0, stats_cmp_lz4 = 0, stats_cmp_zstd1 = 0, stats_cmp_zstd9 = 0;
    uint32_t tile_last_made = 0;    // tiles: the time stamp of the last changed picture
    // the 3DS's input packets: gaps mean the WiFi is too full (the picture makes room)
    int64_t last_input_ms = 0;
    std::atomic<int64_t> input_gap_max{0};
    std::atomic<uint32_t> input_gaps{0}, input_count{0};
    uint32_t input_gaps_seen = 0, input_gaps_logged = 0;
    std::atomic<bool> input_squeeze{false};
    std::atomic<bool> capture_dirty{false}; // the lid changed: update the capture
    double stats_send_ms = 0, stats_send_max_ms = 0, stats_encode_ms = 0; // tiles: per frame
    uint32_t tile_same_count = 0;   // unchanged pictures from Azahar in a row
    uint64_t stats_skipped = 0;     // pictures of Azahar the sender had no time for
    int h264_silent = 0;            // statistics in a row in which the 3DS showed nothing
    int64_t h264_changed_ms = 0;    // when the picture last changed
    bool h264_settled = true;       // a key frame went out since it stands still
    // bits a second of picture data the encoder aims at (the parity comes on top), for the
    // frames a second it really gets (h264_fps) - see H264RateMax
    int h264_bitrate = 2'500'000;
    int h264_fps = 60;              // frames a second the encoder is set to (SetFrameRate)
    int64_t h264_fps_ms = 0;        // ... since then
    double h264_content_gap = 1.0;  // Azahar frames between changed pictures, lately (2: 30 fps)
    // the data rate's judgement, about once a second: receipts' delay in that time (and the
    // usual one), picture data made, when it was last lowered
    int64_t rate_window_ms = 0, rate_delay_sum = 0, rate_delay_n = 0, rate_cut_ms = 0;
    double rate_delay_base = 0;
    int rate_rise_n = 0; // judgements in a row with the receipts clearly later than usual
    uint64_t rate_data_bytes = 0;
    uint64_t stats_rate_cuts = 0, stats_rate_ups = 0;
    // the receipts stopped (a dropout of the WiFi): no new frames meanwhile, see SendH264
    uint32_t ack_progress_seq = 0;
    int64_t ack_progress_ms = 0;    // when the receipts last went further (0: none yet)
    bool h264_stalled = false;
    int64_t h264_stall_since = 0;
    int64_t h264_free_at = 0;  // when the next picture may go (at most ~60 a second)
    int64_t h264_probe_ms = 0; // when a packet last went again during it (ProbeStall)
    uint32_t stats_probes = 0;
    uint64_t stats_stalls = 0, stats_stall_ms = 0, stats_stall_held = 0;
    double h264_pace = 3.0e6;       // bytes a second a frame goes out at (see SendH264)
    bool h264_loss_since_key = true; // a data packet the 3DS could not rebuild since the last key frame
    bool h264_second_key = false;    // send one more key frame right after the first
    // a picture came that the encoder has not turned into a frame yet (also after a frame
    // the encoder skipped: it goes again, else the 3DS kept the older picture)
    bool h264_dirty = true;
    std::vector<uint8_t> h264_yuv, h264_out;
    // statistics for the log (every 10 s)
    int64_t stats_since = 0;
    uint64_t stats_frames = 0, stats_bytes = 0, stats_keys = 0, stats_key_asks = 0, stats_received = 0, stats_lost = 0;

    std::atomic<State> state{State::Disconnected};
    std::atomic<bool> stop_requested{false};
    std::thread thread;
    std::thread video_thread;

    std::mutex host_mutex;
    std::string current_host;
    std::vector<std::string> known_hosts;
    std::vector<std::string> known_consoles; // "3ds-<id>" of the 3DS found before
    std::vector<std::string> rotate_hosts; // the saved 3DS tried in turn (see Connect)

    std::mutex msg_mutex;
    std::deque<std::string> messages;
    std::string connect_hint; // (msg_mutex) see ConnectHint

    std::mutex console_mutex;
    ConsoleState console;
    uint32_t last_packet_id = 0;
    bool have_packet = false;
    bool last_packet_idle = false;         // (console_mutex)
    std::atomic<bool> slow_request{false}; // waiting for the answer to a request that may take long

    std::mutex session_mutex;
    std::string game_name;
    std::atomic<bool> session_dirty{false}; // the 3DS does not know the game yet
    std::atomic<bool> launch_failed{false};
    std::atomic<bool> video_game_ended{false}; // see GameEnded
    std::mutex library_mutex;
    std::string library_text;
    std::atomic<bool> library_dirty{false};
    std::atomic<bool> poll_waiting{false}; // asking for events found the connection busy
    std::atomic<bool> library_unsupported{false}; // the app on the 3DS is older
    std::string launch_path;
    std::atomic<bool> launch_wanted{false};
    std::atomic<bool> stop_game_wanted{false};
    std::atomic<bool> library_wanted{false};
    std::mutex event_mutex; // answers and backup requests from the 3DS
    bool have_answer = false;
    uint32_t answer_id = 0;
    int answer_choice = 0;
    bool bak_list_wanted = false;
    std::string bak_list_path;
    bool restore_wanted = false;
    std::string restore_path;
    int restore_index = 0;
    uint32_t restore_token = 0;
    void SendLibrary();
    void SendSession();

    std::atomic<bool> clock_new{false};
    std::atomic<int64_t> clock_delta{0};
    std::atomic<uint64_t> clock_user_offset{0};
    std::atomic<bool> clock_has_user_offset{false};
    void ReadConsoleClock();

    std::atomic<uint32_t> last_arc_result{0};
    mutable std::mutex last_arc_mutex;
    std::string last_arc_name;
    std::atomic<bool> arc_compressed{true}; // the app knows LINK_CMD_ARCREADZ
    void NoteArcResult(uint16_t status, const std::vector<uint8_t>& out);

    std::atomic<bool> mii_sync_wanted{false};
    void SyncMiis(bool report_unchanged);

    std::atomic<bool> video_wanted{true}; // bottom screen picture on (3DS setting)
    std::atomic<bool> lid_closed{false};  // closed: nobody sees the picture
    std::atomic<bool> idle{false};        // melonDS is the active emulator on the 3DS
    std::atomic<bool> top_wanted{false};  // the 3DS shows the top screen now (LINK_INPUT_TOP)
    std::atomic<bool> state_known{false}; // a packet came since the connection began
    std::atomic<bool> menu_pause{false};  // LINK_INPUT_MENU
    std::atomic<bool> bottom_off{false};  // ... and not the bottom one (LINK_INPUT_NOBOTTOM)
    // ZL + ZR on the 3DS: Azahar's turbo while held (LINK_INPUT_FASTFWD); what it changed, so it
    // is undone exactly (the turbo hotkey of Azahar itself stays as it was)
    void SetLinkTurbo(bool on, bool mute);
    /// from any thread: what the turbo should be (applied on the GUI thread, like Azahar's
    /// own turbo hotkey)
    void WantLinkTurbo(bool on, bool mute);
    std::atomic<int> turbo_want{0}; // bit 0 on, bit 1 muted
    u64 PacedFrame(u64 raw);        // (the picture thread only)
    u64 paced_raw = 0;
    double paced = 0;
    int64_t paced_ms = 0;
    std::mutex turbo_mutex;
    bool link_turbo = false, turbo_was_on = false, turbo_muted = false;
    std::atomic<int> slider{0};           // the 3D slider of the 3DS, 0-255
    bool stereo_on = false;               // ... is up (with hysteresis, see VideoWorker)
    int64_t stereo_since_ms = 0;
    bool game_3d_told = false;            // the game was last given a slider above 0 (log)
    std::atomic<bool> video_resync{true}; // resend everything (new connection)
    /// What the 3DS of a new connection can do (LINK_CMD_VIDEOCAPS): written by the
    /// connection thread under video_mutex, taken over by the picture's thread before it
    /// sends anything to that connection (its own fields are only touched by it).
    struct VideoCaps {
        bool tile_rs = false, tile_ts = false, tile_lz4 = false, tile_lz4x = false;
        bool top_ok = false, tile_top = false, tile_bc1 = false;
        bool h264_supported = false, h264_rs = false;
    };
    VideoCaps caps_pending;   // (video_mutex)
    bool caps_new = false;    // (video_mutex)
    void TakeCaps();          // picture's thread

    // video: what the 3DS should show
    std::mutex video_mutex; // guards the receipts below
    // tiles: what the 3DS has of each (64 pixels per tile; bottom screen, top left eye,
    // top right eye - see kAllTiles), and how exactly
    std::vector<uint16_t> shown_tiles;
    std::vector<uint8_t> tile_level; // 0 exact, 1 half, 2 quarter, 255 unknown -> resend
    std::vector<uint8_t> tile_active;   // the tile is in the picture (its screen is sent)
    std::vector<uint16_t> active_tiles; // ... the list of them
    uint32_t tiles_mode = 0;            // the capture mode they are for
    bool tiles_mode_valid = false;
    bool tiles_layout_due = false;      // tell the 3DS the layout even without tiles
    std::vector<uint16_t> last_frame;
    struct SentPacket {
        uint32_t seq;
        int64_t sent_ms;
        std::vector<uint16_t> tiles;
        bool h264 = false;
        bool parity = false; // H.264 repair packet: losing it breaks nothing
        bool fec = false;    // tiles with parity after the frame (may still be rebuilt)
        uint32_t frame_end = 0; // H.264: seq of the frame's last packet (parity included)
        uint16_t index = 0, parts = 0; // H.264 data packet: its place in the frame, of how many
    };
    std::deque<SentPacket> in_flight;
    // H.264 packets the receipts showed missing but that went again: waiting for their
    // receipt (picture's thread)
    std::deque<SentPacket> nack_wait;
    uint32_t video_frame_id = 0;
    uint32_t video_seq = 0;
    uint32_t refresh_cursor = 0;
    uint32_t scan_start = 0;
    double budget_bytes = 1.5e6; // video data rate, bytes per second
    uint32_t stat_received = 0, stat_lost = 0;
    bool ack_new = false;
    bool ack_valid = false;
    uint32_t ack_seq = 0;
    static constexpr uint32_t kAckRing = 4096; // every confirmed seq (slot = seq % size)
    std::array<uint32_t, kAckRing> acked_ring{};
    uint64_t ack_mask = 0;
    uint8_t video_addr[16] = {}; // sockaddr_in of the 3DS video port
    std::atomic<bool> have_video_addr{false};

    std::mutex req_mutex; // serialises requests
    std::mutex udp_mutex; // keeps udp_sock alive for the video sender
    intptr_t tcp_sock = -1;
    std::mutex sock_mutex;                 // keeps the socket alive for ShutdownTcp
    std::atomic<intptr_t> tcp_live{-1};    // (sock_mutex) tcp_sock for ShutdownTcp
    std::atomic<bool> tcp_dead{false};     // the connection broke (the socket waits for CloseSockets)
    // set by ShutdownTcp: a request waiting for the 3DS gives up within 100 ms (shutdown alone
    // does not wake a wait on Windows - the play time exchange waited out its 20 s timeout)
    std::atomic<bool> tcp_abort{false};
    std::atomic<int64_t> last_reply_ms{0}; // the 3DS last answered a request
    std::atomic<int64_t> last_input_at{0}; // ... last sent an input packet
    intptr_t udp_sock = -1;
    uint32_t seq = 1;
};

Client& Get();

/// The link's folder <user>/Azahar-Link/ (or a folder in it, e.g. "Backups"), with '/' at
/// the end. Same layout as melonDS-Link: Backups, Debug (log), Sync. The first call moves
/// the old <user>/3ds-link over (renaming, nothing copied or deleted).
std::string LinkDir(const std::string& sub = {});

/// A line in <user>/Azahar-Link/Debug/link-log.txt (what the link did, for finding problems).
void Log(const std::string& line);
std::string SinceStart(); // "12.3 s after Azahar started"
// the log can be switched off (Debug menu); on by default
void SetLogging(bool on);
bool Logging();

/// A text in the chosen language (3DS Link > Language; until then Azahar's).
std::string Text(const char* key);
/// The language of the texts: "en", "de", or "" for that of Azahar's interface.
void SetLanguage(const std::string& code);
/// The language the texts are in now ("en" or "de").
std::string Language();

/// Puts a and b in the places of %1 and %2.
std::string Format(std::string text, const std::string& a, const std::string& b = {});

} // namespace Link

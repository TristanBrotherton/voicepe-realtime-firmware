#pragma once

#include "esphome/core/component.h"
#include "esphome/components/microphone/microphone.h"
#include "esphome/components/speaker/speaker.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/portmacro.h>
#include <freertos/ringbuf.h>
#include <freertos/task.h>

#include "utt_gate.h"
#include "ws_disc.h"
#include "ws_rx.h"

namespace esphome {
namespace va_client {

class OnPhaseTrigger;
class OnRepeatedFailureTrigger;
class OnFollowupOpenedTrigger;
class OnAudibleErrorTrigger;
class OnAnnounceTrigger;

class VaClient : public Component {
 public:
  void set_url(const std::string &url) { url_ = url; }
  // Shared secret matching the add-on's device_token; sent as an
  // "Authorization: Bearer" handshake header when non-empty.
  void set_token(const std::string &token) { token_ = token; }
  void set_firmware_version(const std::string &v) { firmware_version_ = v; }
  void set_microphone(microphone::Microphone *m) { mic_ = m; }
  void set_mic_channel(uint8_t c) { mic_channel_ = c; }
  void set_speaker(speaker::Speaker *s) { speaker_ = s; }
  // Enables handsfree barge-in: when true the mic keeps streaming through the
  // `thinking`/`replying` phases instead of being gated off, so the backend's
  // server VAD can hear the user talk over the assistant. On the `listening`
  // transition that follows (server confirmed a barge-in) we flush the PSRAM
  // playback queue so the old TTS stops immediately. When false the firmware
  // keeps the original turn-based behaviour (mic off while the assistant
  // speaks). Relies on the XMOS AEC to suppress speaker→mic echo; see the
  // ~10x leak caveat in CLAUDE.md.
  void set_barge_in(bool v) { barge_in_ = v; }
  // Sets the output-volume multiplier applied to TTS in handle_binary_.
  // Driven from yaml by external_media_player's volume / mute state so the
  // device's physical +/- buttons and mute switch scale our TTS the same
  // way they scale chime announcements played through media_player. (No
  // HA api: block on this firmware — there's no remote slider.) Range
  // [0, 1]; values are clamped on read so callers don't have to bounds-check.
  void set_volume(float v) { volume_ = v; }
  // Utterance playback holds (utt_gate.h; add-ons with utterance framing).
  // rebuffer_ms: after an audible gap mid-utterance, hold the audio that
  // comes back until this much is buffered (0 = off). stall_ms: a hold ends
  // when nothing new arrived for this long. Cushion adapt: each audible gap
  // adds step_ms to every later cushion on this connection, up to max_ms;
  // a minute without one gives a step back (step_ms 0 = off).
  void set_playback_rebuffer_ms(uint32_t ms) { rebuffer_ms_ = ms; }
  void set_playback_stall_ms(uint32_t ms) { hold_stall_ms_ = ms; }
  void set_playback_cushion_adapt(uint32_t step_ms, uint32_t max_ms) {
    cushion_adapt_.configure(step_ms, max_ms, kCushionDecayMs);
  }
  void add_on_phase_trigger(OnPhaseTrigger *t) { phase_triggers_.push_back(t); }
  void add_on_repeated_failure_trigger(OnRepeatedFailureTrigger *t) {
    repeated_failure_triggers_.push_back(t);
  }
  void add_on_followup_opened_trigger(OnFollowupOpenedTrigger *t) {
    followup_opened_triggers_.push_back(t);
  }
  void add_on_audible_error_trigger(OnAudibleErrorTrigger *t) { audible_error_triggers_.push_back(t); }
  void add_on_announce_trigger(OnAnnounceTrigger *t) { announce_triggers_.push_back(t); }

  // ---- Wake protocol v2 -----------------------------------------------------
  // The active wake model's identity and operating point, set from yaml
  // whenever the wake word or sensitivity changes. Reported in every wake
  // message so the backend can attribute wakes, false-wake labels and
  // latency to the exact model/cutoff/window the device ran.
  void set_wake_info(const std::string &model, const std::string &model_sha, uint8_t cutoff,
                     uint8_t window, const std::string &tier) {
    wake_model_ = model;
    wake_model_sha_ = model_sha;
    wake_cutoff_ = cutoff;
    wake_window_ = window;
    wake_tier_ = tier;
  }
  // Called by the yaml wake handler the instant micro_wake_word fires (before
  // the chime) and by the button handler, so the wake message can report how
  // long the chime + echo guard took and which source started the turn. When
  // trigger capture is allowed, also snapshots the pre-roll ring (the audio
  // that triggered the wake) for false-wake review.
  void note_wake_fired(bool from_button);
  // Device-side opt-in for sending the pre-wake snippet; the backend must ALSO
  // request it in hello ("trigger_capture":1).
  void set_trigger_capture_enabled(bool enabled) { trigger_capture_enabled_ = enabled; }
  // Shadow-model detection (optional candidate model running log-only): sent
  // to the backend as metadata, never starts a session.
  void send_shadow_detection(const std::string &model);
  // Wake-word training samples (opt-in, same gates as trigger capture: the
  // "Share wake trigger audio" switch AND the backend's hello). A shadow
  // detection with no real wake within kNearMissDelayMs sends the 5 s ring as
  // a "near_miss" clip (the live model at a lower cutoff almost fired: a hard
  // negative, or a "Hey Leonard" the live model missed). request_sample()
  // sends the ring as it is now, e.g. "ambient" for idle room sound. Only at
  // rest, never during a session, rate-limited per kind.
  void note_shadow_detection();
  bool request_sample(const char *kind);

  bool is_connected() const { return ws_connected_; }

  // Delay (ms) the yaml wake handler waits after the wake chime before opening
  // the mic, so the chime's i2s/DAC tail can't leak into the fresh mic and
  // become a ghost turn. Pushed from the backend `hello` (wake_open_delay_ms);
  // the wake automation reads it via `- delay: !lambda`. Defaults to the safe
  // kWakeOpenDelayMs so an old backend (no key) still behaves sensibly.
  uint32_t get_wake_open_delay_ms() const { return wake_open_delay_ms_; }

  void setup() override;
  void loop() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

  // YAML-callable actions.
  void start_session();
  // Enrollment mode (fork): mic pinned open streaming to the backend, session
  // timers suspended, backend phases ignored. Entered/exited via the backend's
  // {"type":"enroll","mode":...} control message or device-side (button/cap).
  void enroll_start();
  void enroll_stop(bool notify_backend);
  // Sent when the user silences an active session with the center button —
  // the backend treats a fast button-cancel after a wake as a false-wake flag.
  void send_button_cancel();
  // Double-press: explicit false-wake flag, any time.
  void send_false_flag();
  bool enroll_active() const { return this->enroll_mode_; }
  // Stops local playback and tells the backend why: "stop", "wake",
  // "button", "mute" or "residual" ("no_speech" is sent by the watchdog
  // itself). The message carries a per-connection `seq` and, when the add-on
  // frames its audio as utterances, the playing utterance and its fed bytes.
  void send_interrupt(const std::string &reason);
  // Old yaml packages: an interrupt without a reason.
  void send_interrupt() { this->send_interrupt(std::string()); }
  // True while an `announce` utterance (a timer line, an announcement) plays
  // and for kAnnounceStopHoldMs after it finished. The yaml "stop" handler
  // acts on a stop in this window even when no reply is in progress, so the
  // add-on learns the announcement was heard (a heard timer does not ring).
  // Only ever true when the add-on sends utt_start framing.
  bool announce_stop_window() const;
  bool announce_playing() const { return this->announce_playing_; }
  // Called from yaml's on_followup_opened automation AFTER the chime has
  // finished announcing through the speaker (wait_until !is_announcing +
  // i2s tail). Opens the mic for kRequestFollowUpMs. No-op if the device
  // is no longer armed (e.g. user already pressed wake before the chime
  // finished — the new session takes priority).
  void commit_followup_mic();
  // True once this turn has produced audible reply audio (the first
  // non-suppressed binary chunk set turn_t_first_audio_out_; reset to 0 on
  // every start_session()). The yaml "stop" handler uses this to ignore a
  // detection while the user is still asking / the model is still thinking —
  // there is nothing to stop yet, and a false "stop" on the user's own speech
  // would otherwise corrupt the turn (no follow-up window). Reply/follow-up/
  // request-follow-up windows all have it set, so a real barge-in still works.
  bool turn_has_reply_audio() const { return this->turn_t_first_audio_out_ != 0; }

  // True when a "stop" is most likely the reply's own echo, which scores like
  // a real stop: within min_play_ms of the start of the current stretch of
  // reply audio reaching the speaker chain (after the prebuffer and prime; a
  // stretch starts after kAudioStretchGapMs with none fed, so "Done." after
  // the "One moment" clip gets its own), while that audio is still playing or
  // its tail is (kEchoTailMs). An announcement's stretch is only guarded for
  // kAnnounceEchoGuardMs: most of a short timer line would otherwise fall
  // inside min_play_ms, and with it the stop that says the line was heard.
  bool stop_is_reply_echo(uint32_t min_play_ms) const;

  // Called from the static esp-idf event handler trampoline.
  void on_ws_event(int32_t event_id, void *event_data);

  const std::string &current_turn_id() const { return this->turn_id_; }

 protected:
  void connect_();
  void schedule_reconnect_();
  void on_mic_data_(const std::vector<uint8_t> &samples);
  // Tell the backend to drop any uncommitted mic audio NOW. Sent when the mic
  // gate closes mid-stream by TIMER (a follow-up window expiring) — a partial
  // utterance left in OpenAI's input buffer would otherwise be "completed" by a
  // later wake and answered as a stale half-sentence. Clearing at the cut-off
  // source means no reactive clear-on-wake is needed (that one disturbed the
  // server VAD and caused spurious garbage commits). No-op if nothing buffered.
  void send_mic_flush_();
  // Tell the backend a fresh wake started ({"type":"wake"}), for the
  // dangling-VAD guard: a server-VAD end-of-turn before the user speaks is a
  // stale pre-wake segment → backend suppresses its thinking + cancels its
  // garbage response. Sent on every start_session(); old backends ignore it.
  void send_wake_();
  // Mic pre-roll helper (mic-task only, no lock). push appends to the rolling
  // ring while the session is closed; the ring is DISCARDED (not replayed) on
  // session open — see preroll_discard_pending_.
  void preroll_push_(const int16_t *data, size_t n);
  void handle_text_(const std::string &msg);
  // One piece of a binary frame (frame_start: payload_offset 0). Samples
  // split across pieces are kept whole (pcm_rx_).
  void handle_binary_(const uint8_t *data, size_t len, bool frame_start);
  void set_phase_(const std::string &phase);
  // Marshal a phase-LED trigger fire onto the main loop (used to drive the LED
  // ring to `listening`/`idle` from timer callbacks during the follow-up window,
  // independently of a server-sent phase).
  void fire_phase_led_(const std::string &phase);
  void open_followup_window_(uint32_t duration_ms);
  // Queue a JSON text frame for the text sender task if connected (returns
  // false when not connected or the queue is full).
  bool send_text_(const std::string &msg);
  // ack_utt: the frame is the terminal utt_ack (done, cut, dropped) of
  // utterance ack_id; once it has been written, prev_utt no longer carries it.
  bool enqueue_text_(const char *data, size_t len, bool ack_utt = false, uint32_t ack_id = 0);
  // A terminal utt_ack was written to the socket (either sender).
  void note_terminal_ack_written_(uint32_t id);
  // The interrupt message alone (reason, seq, utt/fed); no local cleanup.
  // In utt mode it also starts discarding until the matching interrupt_ack,
  // but only if the message was queued (false: not sent, nothing armed).
  bool send_interrupt_msg_(const char *reason, bool have_utt, uint32_t utt, uint32_t fed);
  // Under ring_mux_: the utterance an interrupt refers to (the playing one,
  // else the latest finished one). False if none.
  bool utt_interrupt_target_locked_(uint32_t &id, uint32_t &fed);
  // Per-turn timing summary for the backend timeline; always sent once per
  // reply/turn end (it used to be logged only on the deferred-idle path).
  void emit_turn_metrics_(const char *reason);
  // Queued false-wake flags (pressed while the link was down) are sent with
  // their age once the WebSocket reconnects.
  void flush_queued_flags_();
  // Trigger snapshot transfer (mic task copies, main loop sends in chunks).
  void send_trigger_chunks_();

  std::string url_;
  std::string token_;
  std::string auth_header_;  // must outlive the esp_websocket_client config
  std::string firmware_version_;
  uint8_t mic_channel_{0};

  microphone::Microphone *mic_{nullptr};
  speaker::Speaker *speaker_{nullptr};

  // esp_websocket_client_handle_t kept opaque to avoid leaking esp-idf into the header.
  void *ws_handle_{nullptr};
  bool ws_connected_{false};

  uint32_t reconnect_delay_ms_{1000};
  // Set when a reconnect timer is in flight. esp_websocket_client emits both
  // DISCONNECTED and CLOSED (and sometimes ERROR) per failure; without this
  // guard we'd double-bump the backoff delay and double-log.
  bool reconnect_pending_{false};

  // Server-driven phase, stored as an atomic enum. set_phase_ WRITES it on
  // the WS task while start_session() (main loop) READS it for the residual-
  // reply check — as a std::string that was a cross-task data race (benign in
  // practice thanks to SSO, but UB). The yaml trigger path still receives the
  // phase as a string parameter; only this cross-task state is an enum.
  enum class Phase : uint8_t { IDLE = 0, LISTENING, THINKING, REPLYING, ENROLLING };
  static Phase phase_from_string_(const std::string &phase);
  static const char *phase_name_(Phase p);
  std::atomic<uint8_t> current_phase_{static_cast<uint8_t>(Phase::IDLE)};
  std::vector<OnPhaseTrigger *> phase_triggers_;
  std::vector<OnRepeatedFailureTrigger *> repeated_failure_triggers_;
  std::vector<OnFollowupOpenedTrigger *> followup_opened_triggers_;
  std::vector<OnAudibleErrorTrigger *> audible_error_triggers_;
  std::vector<OnAnnounceTrigger *> announce_triggers_;

  // ---- Wake protocol v2 state ------------------------------------------------
  // Turn ids are "<boot id>-<counter>": unique across reboots without a clock.
  uint32_t boot_id_{0};
  uint32_t turn_counter_{0};
  std::string turn_id_;
  uint32_t reply_seq_{0};       // replies within this session (follow-ups)
  std::string wake_model_;
  std::string wake_model_sha_;
  uint8_t wake_cutoff_{0};
  uint8_t wake_window_{0};
  std::string wake_tier_;
  uint32_t fire_ms_{0};          // micro_wake_word fired (or button pressed)
  bool fire_from_button_{false};
  // Queued false-wake flags: (turn id, millis at press). Bounded.
  static constexpr size_t kMaxQueuedFlags = 4;
  std::vector<std::pair<std::string, uint32_t>> queued_flags_;
  // Trigger capture: allowed only when BOTH the device switch and the backend
  // (hello trigger_capture=1) agree. Snapshot buffer lives in PSRAM.
  bool trigger_capture_enabled_{false};
  bool backend_trigger_capture_{false};
  bool snapshot_requested_{false};   // main loop -> mic task
  bool snapshot_ready_{false};       // mic task -> main loop
  int16_t *snapshot_buf_{nullptr};
  size_t snapshot_samples_{0};
  size_t snapshot_sent_samples_{0};
  std::string snapshot_turn_;
  // Turn the pending snapshot belongs to, set when the wake is announced. The
  // mic task copies the ring a frame AFTER the wake message goes out, so the
  // snapshot is sent from loop() once it is ready and the session has closed
  // (never competing with live mic audio).
  std::string snapshot_wake_turn_;
  bool snapshot_send_pending_{false};
  // Sample kind of the pending / in-flight snapshot ("" = a wake's trigger).
  std::string snapshot_kind_;
  std::string snapshot_send_kind_;
  uint32_t sample_counter_{0};
  uint32_t shadow_pending_ms_{0};
  static constexpr uint32_t kNearMissDelayMs = 1500;
  // Per-kind budget: at most kSampleBudgetPerHour clips in any rolling hour.
  static constexpr size_t kSampleBudgetPerHour = 20;
  std::vector<uint32_t> near_miss_sent_ms_;
  std::vector<uint32_t> ambient_sent_ms_;
  static constexpr size_t kTriggerChunkSamples = 2048;  // 128 ms per text frame
  // One trigger_audio frame (JSON header + base64 chunk), built in place in a
  // PSRAM buffer allocated once: building it from std::string temporaries on
  // the internal heap aborted the device when an allocation failed after a reply.
  static constexpr size_t kTriggerMsgBytes = 256 + 4 * ((kTriggerChunkSamples * sizeof(int16_t) + 2) / 3) + 1;
  char *trigger_msg_buf_{nullptr};
  // Set by a backend idle that carries "followup":false (a silent,
  // admission-declined turn): close the session without a follow-up window.
  bool next_idle_no_followup_{false};
  // Counts consecutive failed reconnect attempts. Reset to 0 on a clean
  // WS_CONNECTED event. When it hits kRepeatedFailureThreshold we fire the
  // on_repeated_failure trigger exactly once (until the count resets) — yaml
  // plays an audible error chime so the user knows the link is dead.
  uint32_t consecutive_failures_{0};
  bool repeated_failure_fired_{false};
  static constexpr uint32_t kRepeatedFailureThreshold = 5;
  // Don't reset the failure counter/flag the moment WS reconnects — a
  // flapping link (connect → 2 s later disconnect → 5 more fails → another
  // chime) would spam the user. Require kStableConnectionMs of unbroken
  // uptime before declaring "we're properly back" and re-arming the chime.
  static constexpr uint32_t kStableConnectionMs = 30000;
  // WebSocket ping cadence and how long a ping may go unanswered before the
  // connection counts as dead (client defaults: 10 s and 120 s). connect_().
  static constexpr int kWsPingIntervalS = 5;
  static constexpr int kWsPongTimeoutS = 15;

  // Scratch buffers reused on the hot paths to avoid per-callback heap
  // allocation. Each is OWNED BY ONE TASK — never share them across tasks:
  //   mono_buf_  — mic task only (on_mic_data_): i2s stereo-int32 → mono-int16.
  //   tts_buf_   — WS task only (handle_binary_): TTS volume-scaling scratch.
  // They used to be one shared vector; the mic task kept refilling it while
  // the WS task scaled TTS through it → cross-task realloc/write races that
  // dropped garbage samples into the playback ring (audible as hiss).
  std::vector<int16_t> mono_buf_;
  std::vector<int16_t> tts_buf_;

  // Mic -> WebSocket hand-off. The mic callback used to send each 20 ms frame
  // itself with a 10 ms timeout; the ESP-IDF client treats a socket write that
  // times out (returns 0) as a network error and aborts the connection, so a
  // TCP stall of a few tens of ms dropped the whole session (Workshop,
  // 2026-10-16: "transport_poll_write(0)", then "WS disconnected"). The mic
  // callback now only queues frames here (never waits on the network) and a
  // sender task writes them with a timeout long enough to ride out a stall.
  // 1 s was not: on a weak link (2026-10-29) the socket
  // stayed unwritable for over a second while the link recovered, and the
  // write timeout ended a session that would have carried on. Writes now wait
  // kTxStallMaxMs; mic frames that queue up meanwhile past kMicTxBytes are
  // dropped (and counted), so the uplink is never more than ~1 s stale.
  static constexpr size_t kMicTxBytes = 32000;           // 1 s of 16 kHz int16 mono
  static constexpr size_t kMicTxMaxChunk = 3200;         // send at most 100 ms per write
  static constexpr uint32_t kTxStallMaxMs = 5000;        // a stall longer than this is a dead link
  static constexpr uint32_t kMicTxSendTimeoutMs = kTxStallMaxMs;
  RingbufHandle_t mic_tx_rb_{nullptr};
  TaskHandle_t mic_tx_task_{nullptr};
  std::atomic<uint32_t> mic_tx_dropped_{0};
  static void mic_tx_task_fn_(void *arg);
  void mic_tx_loop_();

  // Text -> WebSocket hand-off. Every text frame (start, wake, interrupt,
  // flush, turn_metrics, utt_ack, button and flag messages, trigger audio)
  // goes through this one FIFO and its sender task, for the same reason as
  // the mic: a text send with a 100-200 ms timeout aborted the connection on
  // a short TCP stall (the client treats a timed-out write as a network
  // error), and portMAX_DELAY sends could block the main loop or the WS task.
  // One FIFO also keeps the order: an interrupt is never sent behind a later
  // ack. Each item is a TextTxHdr (connection generation, and whether the
  // frame is a terminal utt_ack) plus the frame; items queued for an earlier
  // connection are dropped, never sent on a new one.
  struct TextTxHdr {
    uint32_t gen;
    uint32_t ack_id;
    uint32_t ack_utt;  // 1: terminal utt_ack of ack_id
  };
  static constexpr size_t kTextTxBytes = 24 * 1024;
  // Bulk frames (trigger audio) leave this much of the queue free, so an
  // interrupt, an ack or a flush can always be queued behind them.
  static constexpr size_t kTextTxReserveBytes = 4 * 1024;
  static constexpr uint32_t kTextTxSendTimeoutMs = kTxStallMaxMs;  // ride out a stall (see kMicTxSendTimeoutMs)
  RingbufHandle_t text_tx_rb_{nullptr};
  TaskHandle_t text_tx_task_{nullptr};
  std::atomic<uint32_t> conn_gen_{0};
  std::atomic<uint32_t> text_tx_dropped_{0};
  std::atomic<bool> text_tx_sending_{false};  // the sender holds a received item
  // millis() of the last failed WebSocket write (either sender); 0 = none.
  // A disconnect right after one is reported as why "tx_timeout".
  std::atomic<uint32_t> last_tx_fail_ms_{0};
  static void text_tx_task_fn_(void *arg);
  void text_tx_loop_();

  // Why the previous connection ended, reported once in the next `start`
  // ("last_disconnect"). After a boot: why "reboot" with the reset reason.
  const char *disc_why_{"reboot"};
  int disc_esp_err_{0};
  int disc_errno_{0};
  int disc_reset_reason_{-1};
  uint32_t disc_up_s_{0};
  bool disc_up_known_{false};
  uint32_t disc_at_ms_{0};
  bool disc_pending_{true};
  // Which call failed (from the client's ERROR text), and whether the
  // DISCONNECTED that carries the error codes is still to come (ws_disc.h).
  WsFailWhere disc_where_{WsFailWhere::NONE};
  bool disc_codes_open_{false};
  uint32_t connected_at_ms_{0};
  std::string build_start_msg_();

  // ---- Utterance framing (utt1) ----------------------------------------------
  // An add-on that owns the speaker frames its audio as utterances:
  // utt_start{id,kind,turn}, binary PCM, utt_end{id,bytes}. The device keeps a
  // descriptor per utterance over the playback ring (stream offsets: bytes
  // written / bytes accepted by the speaker chain since boot) and acks them
  // (utt_ack: playing, progress, done, cut, dropped). Everything here is
  // inert until the first utt_start of a connection: without it the device
  // behaves exactly as before (prebuffer, prime once per turn, suppression
  // until `listening`, stretch-based echo guard).
  enum class UttKind : uint8_t { OTHER = 0, CLIP, ACK, REPLY, RESULT, PROMPT, ANNOUNCE, COACH };
  enum class UttState : uint8_t { QUEUED = 0, PLAYING, DONE, CUT, DROPPED };
  struct Utt {
    uint32_t id{0};
    UttKind kind{UttKind::OTHER};
    UttState st{UttState::QUEUED};
    uint64_t start_off{0};   // ring_in_total_ at utt_start
    uint64_t end_off{0};     // valid once ended
    bool ended{false};
    uint32_t declared{0};    // bytes from utt_end
    uint32_t first_rx_ms{0};
    uint32_t last_progress_ms{0};
    uint32_t und{0};
    bool start_checked{false};
    bool cold{false};
    bool orphan{false};      // from an earlier connection: tracked, never acked
    uint32_t dry_since_ms{0};  // ring and chain empty while playing, since (0 = not dry)
    bool gap_counted{false};   // this dry interval was already counted as a gap
    bool rehold{false};        // ran dry for an audible gap: hold what comes back
    uint32_t rehold_rx_ms{0};  // the rebuffer hold's first tick with audio
  };
  struct UttEvent {
    uint32_t id;
    UttState st;  // PLAYING with progress=true means "progress"
    bool progress;
    bool announce;
    uint32_t fed;
    uint32_t wait_ms;
    uint32_t und;
  };
  static constexpr size_t kMaxUtts = 16;
  Utt utts_[kMaxUtts];
  size_t utt_first_{0};   // index of the oldest descriptor
  size_t utt_count_{0};
  int open_utt_{-1};      // descriptor receiving binary frames (WS task), -1 none
  uint64_t ring_in_total_{0};
  uint64_t ring_out_total_{0};
  // Bumped (under ring_mux_) by every flush of the playback ring, so loop()
  // can tell a flush happened while it was outside the lock in play().
  uint32_t ring_epoch_{0};
  std::atomic<bool> utt_mode_{false};
  std::atomic<bool> utt_discarding_{false};
  // PCM arriving now belongs to no tracked utterance: one whose utt_start
  // found every descriptor in use (acked `dropped`), or the rest of one a
  // local flush cut (barge-in, interrupt). Dropped until the next tracked
  // utt_start; it would otherwise play with no descriptor and no ack.
  std::atomic<bool> utt_drop_pcm_{false};
  std::atomic<uint32_t> utt_discard_seq_{0};
  uint32_t utt_discard_since_ms_{0};
  static constexpr uint32_t kUttDiscardMaxMs = 10000;  // safety net if an ack is lost
  // Safety net if an utt_end is lost: an open utterance fully played with no
  // audio received for this long is ended with what it has (utt_service_).
  // Longer than any pause the add-on keeps open inside a reply (12 s).
  static constexpr uint32_t kUttOpenIdleMaxMs = 20000;
  std::atomic<uint32_t> last_pcm_rx_ms_{0};  // WS task writes, loop() reads
  uint32_t interrupt_seq_{0};
  // Latest finished utterance (for interrupt utt/fed and prev_utt).
  bool last_utt_valid_{false};
  uint32_t last_utt_id_{0};
  uint32_t last_utt_fed_{0};
  uint32_t last_utt_bytes_{0};
  UttState last_utt_st_{UttState::DONE};
  // True once the add-on can have the latest finished utterance's outcome:
  // its terminal utt_ack was written to the socket. Until then (the link was
  // down, the text queue was full, or the frame was dropped as belonging to
  // a connection that ended) the next `start` carries it as prev_utt.
  bool last_utt_reported_{true};
  std::string prev_utt_json_;
  bool utt_dry_{false};
  // Announcement stop window (see announce_stop_window()).
  bool announce_playing_{false};
  uint32_t announce_end_ms_{0};
  // As long as the add-on waits before it rings the timer bell (60 s).
  static constexpr uint32_t kAnnounceStopHoldMs = 60000;
  // The echo scored like a stop in the first second of playback (measured on
  // short replies, 2026-10-28), and at 1.36 s on a timer line (1 of 6 with
  // nobody speaking, cutoff at its strict value). A real stop after this still
  // acts, and the window stays open for a minute after the line.
  static constexpr uint32_t kAnnounceEchoGuardMs = 2000;
  bool stretch_is_announce_{false};  // the current audible stretch is an announcement
  // Start rule from hello (utt mode only; legacy keeps kChainPrimeMs).
  uint32_t chain_prime_ms_{kChainPrimeMs};
  uint32_t utt_cushion_ms_{0};
  static constexpr uint32_t kChainPrimeMaxMs = 600;
  static constexpr uint32_t kUttCushionMaxMs = 1000;
  // Playback holds (utt_gate.h). A start cushion used to end 300 ms after
  // the first byte whatever had arrived, so with a real-time source no
  // cushion beyond about 300 ms could build. A hold now ends when its cushion
  // is buffered, the utterance has ended, or nothing new came for
  // hold_stall_ms_; the slack is only a cap for a source slower than real time.
  uint32_t rebuffer_ms_{300};
  uint32_t hold_stall_ms_{300};
  CushionAdapt cushion_adapt_;
  static constexpr uint32_t kUttHoldSlackMs = 1000;   // hold cap = target + this
  static constexpr uint32_t kUttHoldCapMs = 2000;     // largest cushion, base + adaptive
  static constexpr uint32_t kCushionDecayMs = 60000;  // a minute without a gap gives a step back
  // Ring and chain dry this long while an utterance still has audio to come
  // counts as an audible gap: longer than the i2s buffer (500 ms in the
  // package) that keeps playing after the resampler and mixer ran dry.
  static constexpr uint32_t kUttGapMs = 500;
  Utt *utt_at_(size_t i) { return &this->utts_[(this->utt_first_ + i) % kMaxUtts]; }
  static UttKind utt_kind_from_(const std::string &k);
  static const char *utt_state_name_(UttState st);
  void handle_utt_text_(const std::string &msg, bool is_start);
  // Per-utterance start rule; true = this tick fed prime silence or holds.
  bool utt_start_gate_(uint32_t now_ms);
  // Feeds pending prime silence; true while priming (hold real audio).
  bool feed_prime_(uint32_t now_ms);
  // State transitions, acks, progress ticks, underrun counting.
  void utt_service_(uint32_t now_ms, bool chain_dry);
  void send_utt_events_(const UttEvent *ev, size_t n);
  // Under ring_mux_: mark every unfinished descriptor cut/dropped.
  size_t utt_flush_locked_(UttEvent *ev, size_t cap);

  // Mic pre-roll ring (int16 mono @ kMicSampleRate), allocated in PSRAM. The
  // rolling ring continuously retains the most recent kPreRollMs of mic audio
  // while the session is closed. We DO NOT replay it on session open: during
  // the wake-chime + tail-delay window the ring inevitably captures the chime
  // leaking through the mic (XMOS AEC leaves ~10x), and replaying it fed the
  // chime back to OpenAI as a phantom utterance ("Au!"). Instead, on session
  // open we DISCARD the ring (preroll_discard_pending_), matching marcinnowak79
  // gemini_proxy's ring_buffer_->reset() on start. Trade-off: a word spoken
  // *during* the chime is lost; the user speaks once the listening ring lights.
  // Touched ONLY by the mic task (on_mic_data_) — no lock needed.
  // preroll_discard_pending_ is set by start_session()/commit_followup_mic()
  // (main loop) and consumed by the mic task: a plain bool like streaming_.
  static constexpr uint32_t kMicSampleRate = 16000;  // i2s_mics rate (16 samples/ms)
  // 5 s: holds the wake phrase that fired AND, when the user had to repeat
  // it, the earlier attempt the model missed (opt-in trigger capture: those
  // misses are the training data a retrain needs most). Never replayed.
  static constexpr uint32_t kPreRollMs = 5000;
  int16_t *preroll_buf_{nullptr};
  size_t preroll_capacity_samples_{0};
  size_t preroll_head_{0};   // next write index
  size_t preroll_count_{0};  // valid samples (<= capacity)
  bool preroll_discard_pending_{false};

  // Streaming gate. True while the mic should be forwarded to the server:
  //   - between wake-word start_session() and "listening"/"thinking"
  //   - and again after "idle" for kFollowupMs (in case AI asked a question)
  bool streaming_{false};
  // Enrollment mode: while true, streaming_ stays on, backend phases are
  // ignored, and a hard cap timer guards against a forgotten session.
  bool enroll_mode_{false};
  uint32_t enroll_started_ms_{0};
  static constexpr uint32_t kEnrollMaxMs = 10 * 60 * 1000;
  // Handsfree barge-in toggle, set from yaml (`barge_in:`). See set_barge_in().
  bool barge_in_{true};
  // Set on phase=idle when there's still TTS audio queued — we can't open
  // the mic until the speaker drains, otherwise it picks up its own output.
  // loop() flips this to a live followup window once audio_fill_ hits 0.
  bool followup_pending_{false};
  // Tracks whether the pending follow-up was requested by the server's
  // request_follow_up tool (model asked a question) vs the natural
  // post-reply path. The former wants a longer mic window
  // (kRequestFollowUpMs); the latter uses kFollowupMs (which is 0 by
  // default — no auto-follow-up).
  bool request_follow_up_pending_{false};
  // Set when on_followup_opened has fired and we're waiting on yaml to
  // play the chime + call commit_followup_mic(). Cleared on commit or
  // when a new session preempts. Without this flag a stale
  // commit_followup_mic() call (e.g. delayed lambda after a `Stop` wake
  // word already reset state) would re-open the mic out of nowhere.
  bool followup_armed_{false};
  // Server sends phase=idle when OpenAI is done generating, but we still
  // have audio queued in PSRAM + downstream rings. If we fire the LED
  // trigger immediately the device looks idle while still speaking. Hold
  // the "idle" emission until the queue drains + kFollowupOpenDelayMs.
  bool idle_emit_pending_{false};
  // Set by send_interrupt() so the phase=idle that follows from the server
  // doesn't trigger a follow-up mic window. The user explicitly asked us to
  // stop — they don't want the device sitting there listening.
  bool suppress_followup_{false};
  // Set by send_interrupt() ("stop" word / barge-in). OpenAI bursts the whole
  // reply faster than real-time, so by the time the user says "stop" the audio
  // is already buffered (backend + our PSRAM) and the backend keeps streaming
  // the rest. Flushing our queue isn't enough — handle_binary_ just refills it
  // from the in-flight frames. While this is true we DROP incoming audio so the
  // cancelled reply actually goes silent. Cleared in set_phase_ on the next
  // "idle" (reply ended) or "listening" (a fresh turn's audio is legitimate).
  bool suppress_incoming_audio_{false};
  // Set by send_interrupt() (a local "stop"), cleared in start_session() (the
  // next wake). After a stop the mic gate is CLOSED, so no new turn can begin
  // until a wake — yet OpenAI's server VAD can still fire an end-of-turn for
  // the utterance we just cancelled, which the backend turns into a `thinking`
  // phase. Acting on that strands the LED in `thinking` until the backend's
  // 15 s watchdog (observed live 2026-06-14: "stop" mid-question -> 15 s stuck
  // thinking). While this is true, set_phase_ IGNORES `thinking` — it can only
  // be the stale tail of the cancelled turn (a legitimate `thinking` is always
  // preceded by a wake, which clears this). Scoped to `thinking` only: a web
  // search's replying->thinking has no stop so this stays false (don't break
  // the search animation), and a reply-drain emits no `thinking` (mic gated).
  bool post_stop_guard_{false};
  // Live duration (ms) of the post-reply follow-up window: how long the mic
  // stays open after the assistant finishes so the user can answer back
  // WITHOUT re-saying the wake word. Pushed from the backend add-on in the
  // `hello` handshake (`"follow_up_ms":N`) so it's tunable from the add-on
  // config without reflashing; 0 = disabled (turn-based, mic closes after each
  // reply). Clamped to kFollowupMsMax on parse. The window only opens AFTER the
  // speaker chain drains + kFollowupOpenDelayMs so the assistant's own TTS tail
  // can't leak into the open mic (XMOS AEC ~10x leak).
  uint32_t followup_ms_{0};
  static constexpr uint32_t kFollowupMsMax = 60000;
  // Live delay (ms) between the speaker draining and the follow-up mic opening,
  // also pushed from the backend `hello` ("follow_up_open_delay_ms":N). Covers
  // the i2s ring + DAC tail that plays out after has_buffered_data() goes false,
  // so the mic doesn't catch the reply's own tail. Defaults to the conservative
  // kFollowupOpenDelayMs but is tunable from the add-on (lower = snappier, risk
  // of hearing the tail; higher = safer). Clamped to kFollowupOpenDelayMaxMs.
  uint32_t followup_open_delay_ms_{kFollowupOpenDelayMs};
  static constexpr uint32_t kFollowupOpenDelayMaxMs = 5000;
  // Wake-chime echo guard: delay (ms) the yaml wake handler waits after the
  // wake chime before opening the mic. The wake-path twin of
  // followup_open_delay_ms_ (the follow-up boundary). Pushed from the backend
  // `hello` ("wake_open_delay_ms":N); read by yaml via get_wake_open_delay_ms().
  // Default 700 matches the backend default so a device on an old backend (no
  // key in hello) still gets the safe value rather than the old hardcoded 400.
  static constexpr uint32_t kWakeOpenDelayMs = 700;
  uint32_t wake_open_delay_ms_{kWakeOpenDelayMs};
  // Playback jitter buffer ("prebuffer"). Before starting/resuming playback we
  // hold audio in the PSRAM ring until at least this many ms have accumulated
  // (or a short deadline elapses), so the downstream resampler/mixer/i2s chain
  // starts with a cushion and a network jitter gap (we see 100-340 ms gaps)
  // doesn't dry it out → audible crackle. Pushed from the backend `hello`
  // ("playback_prebuffer_ms":N) so it's tunable without reflashing; clamped to
  // kPlaybackPrebufferMaxMs. 0 = disabled (play immediately, old behaviour).
  // Re-armed whenever the ring drains to empty (reply start AND post-underflow).
  uint32_t playback_prebuffer_ms_{0};
  static constexpr uint32_t kPlaybackPrebufferMaxMs = 2000;
  static constexpr uint32_t kPlaybackSampleRate = 24000;  // incoming TTS PCM rate
  // True while we're accumulating the prebuffer cushion (holding playback).
  // Touched by handle_binary_ (WS task, arms it) + loop() (main task, releases);
  // plain flag like streaming_, the tiny race is harmless.
  bool playback_priming_{false};
  // True after the first real PCM bytes of this turn have been accepted by
  // the speaker chain. The startup prebuffer is a once-per-turn cushion; it
  // must not re-arm every time the PSRAM producer ring briefly becomes empty.
  bool reply_audio_started_this_turn_{false};
  // millis() when priming started (first byte after the ring was empty); used
  // for the prime deadline so real-time (non-burst) audio still starts promptly.
  uint32_t prime_started_ms_{0};

  // Resampler cold-start SILENCE-PRIME (crackle fix). The resampler does NOT
  // idle-timeout (verified vs ESPHome source): resample(stop_gracefully=false)
  // never returns FINISHED and its output mixer-source is timeout:never, so the
  // chain stays WARM between normal replies. It goes COLD only after an explicit
  // `speaker.stop: media_resampling_speaker` (yaml interrupt / "stop" / wake /
  // follow-up), which tears the task down (is_stopped()==true). The next reply
  // then cold-starts a fresh AudioResampler whose windowed-sinc FIR begins from a
  // zero state → a startup-transient click. A PSRAM prebuffer can't fix it (the
  // transient is downstream of the ring). Fix: when cold, feed kChainPrimeMs of
  // SILENCE first so the FIR settles to a clean zero output before real audio.
  // At reply start, cold = resampler is_stopped() (precise, true exactly
  // post-speaker.stop) OR, as a backup, nothing fed for > kChainColdMs. The
  // timer fallback is disabled after the first real PCM is accepted so a long
  // tool pause cannot fabricate a prime in the middle of speech.
  // 200 ms, not the original 60: with 60 ms a short reply ("Done.") was
  // often not heard at all and longer ones lost their first word; 200 ms of
  // silence first fixed both on a Voice PE for about 90 ms more latency
  // before the first word (400 ms also fixed it, for about 410 ms).
  static constexpr uint32_t kChainPrimeMs = 200;  // silence lead at a cold reply start (legacy; utt default)
  static constexpr uint32_t kChainColdMs = 600;   // backup timer; is_stopped() is the primary signal
  // Bytes of silence still to feed this cold-start (24kHz mono 16-bit). >0 while
  // priming; loop() feeds silence and holds real-audio drain until it reaches 0.
  size_t chain_prime_remaining_{0};
  // millis() of the last time we fed the resampler ANYTHING (silence or real).
  // Used to detect a cold chain: now - last_fed_ms_ > kChainColdMs. 0 = never fed.
  uint32_t last_fed_ms_{0};
  // Mid-reply dry-chain telemetry. The I2S speaker owns silence insertion at
  // the DMA boundary; feeding zero PCM here can splice silence into speech
  // that is still buffered farther downstream. Instead, observe transitions
  // where the PSRAM producer ring and the resampler/mixer buffers are both
  // empty while the server still says REPLYING. The latch counts one event per
  // dry interval rather than once per loop tick.
  bool reply_chain_dry_{false};
  uint32_t reply_chain_dry_events_this_turn_{0};
  // Legacy compile-time default, kept for reference. The live value now comes
  // from the backend (followup_ms_); this stays 0 so a device talking to an
  // old backend that doesn't send follow_up_ms keeps the turn-based behaviour.
  static constexpr uint32_t kFollowupMs = 0;
  // Used when the server explicitly requests a follow-up via the
  // request_follow_up tool — overrides kFollowupMs for a single turn.
  // Longer than the default because the model asked a real question
  // and the user might pause before answering.
  static constexpr uint32_t kRequestFollowUpMs = 10000;
  // After start_session() we wait this long for the server to emit
  // phase=listening (i.e. server VAD heard speech). If nothing comes, the
  // user pressed wake/button and stayed silent — close the session so we
  // don't sit there with the mic open eating OpenAI minutes.
  static constexpr uint32_t kNoSpeechTimeoutMs = 12000;
  // After our PSRAM queue drains there's still audio in flight:
  //   resampler ring 4800 B (≈ 50 ms)
  //   mixer source buffer 100 ms
  //   i2s_audio_speaker buffer_duration 500 ms
  //   XMOS DSP pipeline / DAC analog tail ≈ 100 ms
  // Sum ≈ 750 ms. We add headroom so a slow drain doesn't leak TTS into
  // the mic — every leak triggers the server VAD because the XMOS AEC
  // doesn't fully cancel our own speaker output (M3.2 measured ~10× leak).
  static constexpr uint32_t kFollowupOpenDelayMs = 1500;
  // Hard ceiling on how long we'll wait for the speaker chain to drain
  // (resampler ring + mixer source ring, via has_buffered_data()) after
  // PSRAM hits 0 before giving up and proceeding anyway. Should be >
  // the worst-case downstream buffer (resampler + mixer source ~150 ms,
  // plus play-out time of whatever was in flight) by a comfortable
  // margin, but short enough that a wedged speaker doesn't lock the
  // LED in `replying` forever.
  static constexpr uint32_t kSpeakerStopTimeoutMs = 3000;

  // True while we're waiting for the downstream speaker chain to actually
  // finish playing the TTS we wrote into it. Entered when audio_fill_
  // hits 0 with followup_pending_ set; exited when
  // !speaker_->has_buffered_data() OR kSpeakerStopTimeoutMs elapses.
  bool waiting_for_speaker_stop_{false};
  // millis() snapshot from when waiting_for_speaker_stop_ went true.
  // Used to fire the fallback timeout if the chain never drains.
  uint32_t speaker_stop_wait_started_ms_{0};

  // Tracks the opcode of the in-flight WS message so we can route
  // continuation frames (op_code = 0) to the same handler.
  bool last_data_was_binary_{false};
  // WS task only. esp_websocket_client delivers a frame in as many pieces as
  // TCP reads return (ws_rx.h): text frames are parsed whole, and a sample
  // split between two pieces of PCM is kept whole.
  static constexpr size_t kTextRxMaxBytes = 16 * 1024;
  WsTextAssembler text_rx_{kTextRxMaxBytes};
  PcmAligner pcm_rx_;
  std::string text_rx_msg_;

  // Output volume multiplier in [0, 1], updated from yaml whenever
  // external_media_player.volume / mute changes. Defaults to 1.0 so a
  // stand-alone va_client (no media_player wiring) still plays audibly.
  float volume_{1.0f};

  // Ring buffer for pending TTS audio, allocated in PSRAM. The server can
  // burst the entire response in ~200 ms; we buffer here and drain into
  // speaker.play() from loop() to keep playback smooth.
  //
  // 2 MB / (24000 Hz × 2 B) ≈ 43 s of headroom. A 30 s monologue arriving
  // in ~1 s would peak at ~1.4 MB; this size gives ~40 % overhead on top.
  // PSRAM is 8 MB on the Voice PE so cost is negligible.
  uint8_t *audio_buf_{nullptr};
  static constexpr size_t kAudioBufBytes = 2 * 1024 * 1024;
  size_t audio_head_{0};  // read pos (next byte to play)
  size_t audio_tail_{0};  // write pos (next byte to fill)
  size_t audio_fill_{0};  // bytes currently queued (audio_tail_ ≥ audio_head_ when not wrapped)
  // ESP32-S3 is dual-core: handle_binary_ runs in the esp-idf
  // websocket task (background) while loop() runs in the main app task,
  // typically on the other core. Both touch audio_head_/tail_/fill_
  // and the PSRAM data they index; without sync we hit races where
  // fill_ goes inconsistent, the reader sees the new tail before the
  // memcpy is visible, or two non-atomic increments lose each other.
  // The DAC then plays whatever bytes happened to be at those PSRAM
  // offsets — audible as "speech drops into hiss" mid-utterance.
  // portMUX is the cheapest cross-core primitive: a spinlock that
  // also masks interrupts on the holding core. Critical sections
  // are tiny (a few field updates + ≤2 memcpys of at most a few KB
  // per WS frame), so contention is negligible.
  portMUX_TYPE ring_mux_ = portMUX_INITIALIZER_UNLOCKED;

  // Per-turn latency anchors (millis()-relative). Captured at each state
  // transition; flushed as one summary line when the deferred phase=idle
  // emit fires (i.e. when the speaker has actually drained). Zero means
  // "not yet hit this milestone this turn".
  uint32_t turn_t_wake_{0};               // start_session() (mic opens)
  uint32_t turn_t_listening_{0};          // server's first phase=listening
  uint32_t turn_t_thinking_{0};           // server's phase=thinking (end-of-speech)
  uint32_t turn_t_first_audio_out_{0};    // first binary chunk arrived from server
  // Per-reply timing for the backend timeline. Separate from the turn_t_*
  // anchors above (turn_t_first_audio_out_ also drives turn_has_reply_audio()
  // and must stay set through the follow-up window). Re-anchored when a
  // follow-up window opens so each reply in a session is timed.
  uint32_t reply_t_anchor_{0};            // mic opened (wake) or follow-up window opened
  uint32_t reply_t_listening_{0};
  uint32_t reply_t_thinking_{0};
  uint32_t reply_t_first_audio_{0};
  uint32_t reply_t_first_audible_{0};     // first real reply bytes accepted by the speaker
  bool turn_metrics_sent_{false};
  // Exact identity from the ordered output_batch_end marker. It is echoed only
  // by the matching successful reply drain and cleared at every turn boundary.
  std::string output_batch_id_;

  // Diagnostics for the "speech sometimes drops into hiss / noise"
  // symptom. We don't know the cause yet, so we measure three things
  // simultaneously and let the logs tell us which one (if any) fires
  // during a bad reply.
  //
  //  1) WS frame inter-arrival time. If the bridge stalls and audio
  //     arrives in bursts with > kWsGapWarnMs silence between, the
  //     downstream chain may underrun and inject silence/noise. We log
  //     each large gap with the duration and how full the PSRAM ring
  //     was at the time.
  //  2) TTS clipping. Software gain is disabled, so clipping is
  //     mathematically impossible while volume_ ≤ 1. Counter stays as
  //     a tripwire — if anyone reintroduces a >1 scale factor, the
  //     per-turn summary will surface it before users hear the rasp.
  //  3) Downstream underrun. speaker_->has_buffered_data() = false
  //     while audio_fill_ > 0 means the resampler/mixer/i2s chain ran
  //     dry while we still had PSRAM to feed it — bug or stall in the
  //     downstream side. We log the first underrun per reply.
  uint32_t last_binary_ms_{0};
  // stop_is_reply_echo(): when reply audio was last fed to the speaker chain,
  // and when the current stretch of it began (millis; 0 = none this session).
  uint32_t last_reply_fed_ms_{0};
  uint32_t audible_stretch_start_ms_{0};
  // A pause this long in feeding reply audio starts a new stretch: longer
  // than the live stream's own stalls (seen up to ~600 ms), shorter than the
  // gap between a "One moment" clip and the result that follows it.
  static constexpr uint32_t kAudioStretchGapMs = 800;
  // The last fed audio is still audible this long: the speaker chain holds
  // ~600 ms beyond the last feed (i2s 500 ms plus resampler/mixer), then room
  // echo and the stop model's sliding window. Keep the yaml stop_echo_hold_ms
  // (measured from the chain draining) at or above kAudioStretchGapMs.
  static constexpr uint32_t kEchoTailMs = 1600;
  uint32_t ws_gap_count_{0};       // # gaps > kWsGapWarnMs in this turn
  uint32_t ws_gap_max_ms_{0};      // largest gap observed this turn
  uint32_t clipped_samples_{0};    // clipped samples in this turn
  bool underrun_logged_this_turn_{false};
  static constexpr uint32_t kWsGapWarnMs = 80;  // > ~3× normal 20 ms frame
};

}  // namespace va_client
}  // namespace esphome

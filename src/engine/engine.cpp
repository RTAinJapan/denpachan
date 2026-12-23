#include "engine.h"

#include <spdlog/spdlog.h>

#include <cctype>
#include <set>
#include <stdexcept>

#include "audio_devices.h"
#include "denpachan/ffmpeg_runtime.h"
#include "output_devices.h"

using nlohmann::json;

namespace denpachan::engine {

namespace {

constexpr int64_t kAudioRetryMs = 5000;
constexpr int64_t kFfmpegRetryMs = 10'000;  // FFmpeg が無いとき、探し直す間隔

std::atomic<bool> g_ffmpeg_available{false};

std::wstring num(int v) { return std::to_wstring(v); }

const char* worker_state_name(WorkerState s) {
    switch (s) {
    case WorkerState::Stopped:
        return "stopped";
    case WorkerState::Running:
        return "running";
    case WorkerState::Restarting:
        return "restarting";
    }
    return "unknown";
}

const char* video_state_name(uint32_t s) {
    switch (worker_status::VideoState(s)) {
    case worker_status::VideoState::Waiting:
        return "waiting";
    case worker_status::VideoState::Live:
        return "live";
    case worker_status::VideoState::Hold:
        return "hold";
    }
    return "unknown";
}

// worker や engine が作ったメッセージ (ui_message.h の JSON 文字列) を状態に載せる形にする。空なら null。
// 読めないもの (共有メモリで切れたなど) は文のまま "text" で渡す
json message_json(std::string_view s) {
    if (s.empty()) return nullptr;
    json j = json::parse(s, nullptr, false);
    if (j.is_object() && j.contains("id") && j.at("id").is_string()) return j;
    return {{"id", "text"}, {"text", std::string(s)}};
}

int channel_param(const json& params) {
    const int ch = params.at("ch").get<int>();
    if (ch < 1 || ch > kMaxChannels) throw std::runtime_error("ch must be 1-" + std::to_string(kMaxChannels));
    return ch;
}

// メトリクスの受信口へ返すチャンネルの設定から、RTMP のキーと pull の URL を外す (有無だけ残す)
void strip_channel_secrets(json& channel) {
    if (!channel.contains("source") || !channel.at("source").is_object()) return;
    auto& s = channel.at("source");
    for (const char* key : {"key", "url"}) {
        if (!s.contains(key)) continue;
        s[std::string("has") + char(std::toupper(key[0])) + (key + 1)] = !s.at(key).get<std::string>().empty();
        s.erase(key);
    }
}

}  // namespace

bool ffmpeg_available() { return g_ffmpeg_available.load(); }

void Engine::check_ffmpeg_locked() {
    last_ffmpeg_check_qpc_ = qpc_now();
    const auto result = ffmpeg_runtime::check_all();
    const bool was_ok = ffmpeg_ok_;
    const std::string old_message = ffmpeg_message_;
    ffmpeg_ok_ = result.ok;
    ffmpeg_message_ = result.message;
    g_ffmpeg_available = result.ok;
    if (result.ok && !was_ok) {
        spdlog::info("FFmpeg found (avcodec {}.{}): {}", avcodec_version() >> 16, (avcodec_version() >> 8) & 0xff,
                     to_utf8(ffmpeg_runtime::loaded_dir()));
        for (const auto& ch : config_.channels) apply_channel_locked(ch.id);
    } else if (!result.ok && result.message != old_message) {
        spdlog::error("{}", result.message);
    }
}

Engine::Engine(std::wstring config_path, std::wstring worker_exe, std::wstring log_dir)
    : config_path_(std::move(config_path)), worker_exe_(std::move(worker_exe)), log_dir_(std::move(log_dir)) {
    for (int i = 0; i < kMaxChannels; ++i) workers_[size_t(i)] = std::make_unique<WorkerProcess>(i + 1, worker_exe_);
    const std::wstring dir = worker_exe_.substr(0, worker_exe_.find_last_of(L"\\/"));
    rtmpd_ = std::make_unique<WorkerProcess>(0, dir + L"\\denpachan-rtmpd.exe", "rtmpd");
}

Engine::~Engine() = default;

void Engine::init() {
    std::lock_guard lk(mutex_);
    std::string error;
    if (load_config(config_path_, config_, error)) {
        spdlog::info("config loaded: {}", to_utf8(config_path_));
    } else if (error == "not found") {
        config_ = default_config();
        save_locked();
        spdlog::info("config created: {}", to_utf8(config_path_));
    } else {
        // 壊れた設定は退避して既定値で起動する (全チャンネル停止)
        spdlog::error("config is invalid ({}); starting with defaults", error);
        MoveFileExW(config_path_.c_str(), (config_path_ + L".broken").c_str(), MOVEFILE_REPLACE_EXISTING);
        config_ = default_config();
        save_locked();
    }
    // 使うチャンネル数より後ろのチャンネルは動かさない (設定ファイルを手で直したときなど)
    if (stop_unused_channels(config_)) save_locked();

    // 仮想カメラの共有メモリを保持する (誰も開いていないと最後のフレームが消えるため)
    for (int cam = 1; cam <= vcam::kNumCams; ++cam) {
        vcam_headers_[cam - 1] = vcam::open_shared(vcam_mappings_[cam - 1], cam);
        if (!vcam_headers_[cam - 1]) spdlog::warn("vcam {}: cannot open shared memory", cam);
    }

    routes_ = rtmp_routes::open_shared(routes_mapping_);
    if (!routes_) {
        // 前の版の rtmpd が、版の違う振り分けの共有メモリを持ったまま動いている (worker を残して engine だけ入れ替えた)。
        // 止めれば共有メモリが消えるので、作り直す。止めないと RTMP の振り分けが効かず、新しい rtmpd は 1935 番を使えない
        spdlog::warn("RTMP routes shared memory is from another version; stopping the leftover rtmpd");
        rtmpd_->stop_leftover();
        routes_ = rtmp_routes::open_shared(routes_mapping_);
        if (!routes_) spdlog::error("cannot open RTMP routes shared memory");
    }

    // 前回動いていたチャンネルを再開する (同じ設定で動いている worker / rtmpd は引き継ぐ)。
    // FFmpeg が無ければ worker は起動しない (見つかった時点で起動する)
    apply_rtmp_locked();
    check_ffmpeg_locked();
    if (!ffmpeg_ok_) {
        for (const auto& ch : config_.channels) apply_channel_locked(ch.id);
    }
    audio_.apply(config_);
    start_audio_device_watch();
    last_audio_changes_ = audio_device_changes();
}

void Engine::apply_rtmp_locked() {
    rtmp_routes::Route routes[rtmp_routes::kMaxRoutes] = {};
    bool any_push = false;
    for (const auto& c : config_.channels) {
        auto& r = routes[c.id - 1];
        r.ch = uint32_t(c.id);
        if (!c.enabled || c.source.protocol != "rtmp" || c.source.mode != "push") continue;
        r.enabled = 1;
        strncpy_s(r.app, c.source.app.c_str(), _TRUNCATE);
        strncpy_s(r.key, c.source.key.c_str(), _TRUNCATE);
        any_push = true;
    }
    if (routes_) rtmp_routes::write_routes(routes_, routes);

    if (any_push) {
        const auto& g = config_.general;
        rtmpd_->start(L"--port " + num(g.rtmp_port) + L" --bind " + quote_arg(from_utf8(g.rtmp_bind)) + L" --idle-timeout-ms " +
                      num(g.rtmp_idle_timeout_ms) + L" --log-file " + quote_arg(log_dir_ + L"\\rtmpd.log"));
    } else {
        rtmpd_->stop();
    }
}

void Engine::tick() {
    std::lock_guard lk(mutex_);
    rtmpd_->poll();
    bool worker_missing_ffmpeg = false;
    for (auto& w : workers_) {
        w->poll();
        worker_missing_ffmpeg |= w->take_ffmpeg_unavailable();
    }
    // FFmpeg が無ければ時々探し直す (入れたら engine を再起動しなくても動き出す)。
    // worker が見つけられなかったとき (動いている間に消された等) も確かめ直し、無ければチャンネルを止めて待つ。
    // engine からは見えるのに worker が読めないときは、worker 側の 10 秒ごとの再起動に任せる
    if (worker_missing_ffmpeg || (!ffmpeg_ok_ && qpc_now() - last_ffmpeg_check_qpc_ > qpc_from_ms(kFfmpegRetryMs))) {
        check_ffmpeg_locked();
        if (!ffmpeg_ok_) {
            for (const auto& ch : config_.channels) apply_channel_locked(ch.id);
        }
    }
    // デバイスが増減したら、見つからなかったデバイスをすぐに探し直す (それ以外は kAudioRetryMs ごと)
    const uint64_t changes = audio_device_changes();
    const bool devices_changed = changes != last_audio_changes_;
    last_audio_changes_ = changes;
    if (audio_.has_missing() && (devices_changed || qpc_now() - last_audio_retry_qpc_ > qpc_from_ms(kAudioRetryMs))) {
        last_audio_retry_qpc_ = qpc_now();
        audio_.apply(config_);
    }
}

void Engine::shutdown(bool stop_workers) {
    std::lock_guard lk(mutex_);
    stop_audio_device_watch();
    if (stop_workers) {
        for (auto& w : workers_) w->stop();
        rtmpd_->stop();
    }
}

void Engine::save_locked() {
    ++config_revision_;  // 保存に失敗しても、動いている設定は変わっている
    std::string error;
    if (!save_config(config_path_, config_, error)) spdlog::error("cannot save config: {}", error);
}

std::wstring Engine::worker_args(const ChannelConfig& ch) const {
    const auto& s = ch.source;
    std::wstring a = L"--ch " + num(ch.id) + L" --cam " + num(ch.vcam) + L" --buffer " + num(ch.playout_buffer_ms) + L" --stall-ms " +
                     num(config_.general.stall_ms);
    if (s.protocol == "rtmp" && s.mode == "push") {
        a += L" --input rtmp-push";  // rtmpd がこのチャンネルの FLV リングに書く
    } else if (s.protocol == "rtmp") {
        a += L" --input url --url " + quote_arg(from_utf8(s.url));
    } else {
        a += L" --input srt --srt-mode " + from_utf8(s.mode) + L" --host " + quote_arg(from_utf8(s.host)) + L" --port " + num(s.port) +
             L" --latency " + num(s.latency_ms);
        if (!s.passphrase.empty()) a += L" --passphrase " + quote_arg(from_utf8(s.passphrase));
        if (s.pbkeylen != 0) a += L" --pbkeylen " + num(s.pbkeylen);
        if (!s.streamid.empty()) a += L" --streamid " + quote_arg(from_utf8(s.streamid));
    }
    if (!config_.general.av_sync) a += L" --no-av-sync";
    a += L" --log-file " + quote_arg(log_dir_ + L"\\ch" + num(ch.id) + L".log");
    if (!ch.debug_args.empty()) a += L" " + from_utf8(ch.debug_args);
    return a;
}

void Engine::apply_channel_locked(int ch) {
    const auto& c = config_.channels[size_t(ch - 1)];
    auto& w = *workers_[size_t(ch - 1)];
    // 録画の設定は共有メモリで渡す (worker を再起動しない)。起動前に書いておけば起動時に読まれる。
    json record = c.record;
    record["name"] = c.name;
    w.set_record_config(record.dump());
    if (c.enabled && ffmpeg_ok_) {
        w.start(worker_args(c));  // 同じ設定で動いていれば何もしない
    } else {
        w.stop();
    }
}

json Engine::handle(const std::string& method, const json& params) {
    if (method == "listAudioDevices") {
        // engine の状態を使わないので、ロックの外で作る。ASIO ドライバを初期化してチャンネル数を調べるので時間がかかることがあり、
        // ドライバが固まるとロックを持ったままになって、tick (worker の監視) まで止まってしまう
        json arr = json::array();
        for (const auto& d : list_output_devices()) {
            arr.push_back({{"id", to_utf8(d.id)},
                           {"name", to_utf8(d.name)},
                           {"channels", d.channels},
                           {"sampleRate", d.sample_rate},
                           {"api", d.asio ? "asio" : "wasapi"}});
        }
        return arr;
    }

    std::lock_guard lk(mutex_);

    if (method == "getConfig") return to_json(config_, JsonForm::Ipc);
    if (method == "getState") return state_locked();

    if (method == "startChannel" || method == "stopChannel") {
        const int ch = channel_param(params);
        if (method == "startChannel" && ch > config_.general.channel_count) {
            throw std::runtime_error("ch" + std::to_string(ch) + " is not in use (channelCount is " +
                                     std::to_string(config_.general.channel_count) + ")");
        }
        config_.channels[size_t(ch - 1)].enabled = method == "startChannel";
        save_locked();
        apply_rtmp_locked();
        apply_channel_locked(ch);
        audio_.apply(config_);
        return {{"ok", true}};
    }

    if (method == "patchChannel") {
        // JSON Merge Patch (RFC 7396) で一部だけ変更する
        const int ch = channel_param(params);
        json j = to_json(config_.channels[size_t(ch - 1)], JsonForm::Internal);
        j.merge_patch(params.at("patch"));
        Config candidate = config_;
        candidate.channels[size_t(ch - 1)] = channel_from_json(j, ch);
        if (auto err = validate(candidate)) throw std::runtime_error(*err);
        config_ = candidate;
        save_locked();
        apply_rtmp_locked();
        apply_channel_locked(ch);  // worker に渡す設定が変わっていれば再起動される
        audio_.apply(config_);
        return to_json(config_.channels[size_t(ch - 1)], JsonForm::Ipc);
    }

    if (method == "patchGeneral") {
        json j = to_json(config_.general, JsonForm::Internal);
        j.merge_patch(params.at("patch"));
        Config candidate = config_;
        candidate.general = general_from_json(j);
        make_room_for_new_channels(candidate, config_.general.channel_count);
        if (auto err = validate(candidate)) throw std::runtime_error(*err);
        stop_unused_channels(candidate);  // 使うチャンネル数を減らしたら、外れたチャンネルは止める
        config_ = candidate;
        save_locked();
        apply_rtmp_locked();
        for (const auto& c : config_.channels) apply_channel_locked(c.id);
        audio_.apply(config_);
        return to_json(config_.general, JsonForm::Ipc);
    }

    if (method == "setRecording") {
        // 録画のオン・オフ (受信は止めない)
        const int ch = channel_param(params);
        config_.channels[size_t(ch - 1)].record["enabled"] = params.at("enabled").get<bool>();
        save_locked();
        apply_channel_locked(ch);
        return {{"ok", true}};
    }

    if (method == "setMute") {
        const int ch = channel_param(params);
        const bool mute = params.at("mute").get<bool>();
        config_.channels[size_t(ch - 1)].audio.mute = mute;
        save_locked();
        audio_.set_mute(ch, mute);
        return {{"ok", true}};
    }

    if (method == "resetCam") {
        const int cam = params.at("cam").get<int>();
        if (cam < 1 || cam > vcam::kNumCams || !vcam_headers_[cam - 1]) throw std::runtime_error("invalid cam");
        vcam::reset_display(vcam_headers_[cam - 1]);
        return {{"ok", true}};
    }

    if (method == "shutdown") {
        // UI の「終了」: 応答を返してから main ループが止める
        shutdown_request_ = params.value("keepWorkers", false) ? 2 : 1;
        return {{"ok", true}};
    }

    throw std::runtime_error("unknown method: " + method);
}

json Engine::state() {
    std::lock_guard lk(mutex_);
    return state_locked();
}

std::pair<json, json> Engine::state_with_channels() {
    std::lock_guard lk(mutex_);
    json state = state_locked();
    json channels = channels_view_.build(state, config_, qpc_now());
    last_channels_ = channels;
    return {std::move(state), std::move(channels)};
}

MetricsConfig Engine::metrics_config() {
    std::lock_guard lk(mutex_);
    return config_.general.metrics;
}

json Engine::metrics_hello() {
    std::lock_guard lk(mutex_);
    return {{"event", "hello"},
            {"version", DENPACHAN_VERSION},
            {"channelCount", config_.general.channel_count},
            {"allowControl", config_.general.metrics.allow_control},
            {"allowConfigure", config_.general.metrics.allow_control && config_.general.metrics.allow_configure},
            {"intervalMs", 1000}};
}

json Engine::handle_remote(const std::string& method, const json& params) {
    if (method == "getState") return state();
    if (method == "getChannels") {
        {
            std::lock_guard lk(mutex_);
            if (!last_channels_.is_null()) return last_channels_;
        }
        return state_with_channels().second;
    }
    if (method == "getConfig") {
        json c = handle("getConfig", params);
        for (auto& ch : c.at("channels")) strip_channel_secrets(ch);
        return c;
    }
    static const std::set<std::string> control = {"startChannel", "stopChannel", "setRecording", "patchChannel"};
    if (!control.count(method)) throw std::runtime_error("method not allowed: " + method);
    const int ch = channel_param(params);
    bool allow_configure = false;
    {
        std::lock_guard lk(mutex_);
        if (!config_.general.metrics.allow_control) throw std::runtime_error("control is disabled (metrics.allowControl is off)");
        if (!config_.channels[size_t(ch - 1)].test_slot) {
            throw std::runtime_error("ch" + std::to_string(ch) + " is not a test slot (testSlot is off)");
        }
        allow_configure = config_.general.metrics.allow_configure;
    }
    if (method == "patchChannel") {
        // 変えてよいのは latency と名前だけ (ポート・パスフレーズ・録画先などは画面で決める)。
        // allowConfigure が on なら、受信の設定 (source の中) も変えられる: bot が、フローの出力や RTMP サーバに合わせて
        // 設定を入れる。source の外 (録画先、音声の出力先、仮想カメラ、配信テスト用の印) は、on でも変えられない。
        // 値が正しいか (ポートの重複、パスフレーズの長さなど) は、画面からの変更と同じ validate が見る
        const json& patch = params.at("patch");
        const auto refuse = [&] {
            throw std::runtime_error(allow_configure ? "only name and source.* can be changed"
                                                     : "only name and source.latencyMs can be changed (metrics.allowConfigure is off)");
        };
        // source の中で変えられる項目と、その型
        static const std::set<std::string> source_strings = {"protocol", "mode", "host", "passphrase", "streamId", "app", "key", "url"};
        static const std::set<std::string> source_integers = {"port", "latencyMs", "pbkeylen"};
        if (!patch.is_object()) refuse();
        for (const auto& [key, value] : patch.items()) {
            if (key == "name") {
                if (!value.is_string()) refuse();
            } else if (key == "source") {
                if (!value.is_object()) refuse();
                for (const auto& [skey, svalue] : value.items()) {
                    if (skey == "latencyMs") {
                        if (!svalue.is_number_integer()) refuse();
                    } else if (!allow_configure) {
                        refuse();
                    } else if (source_strings.count(skey)) {
                        if (!svalue.is_string()) refuse();
                    } else if (source_integers.count(skey)) {
                        if (!svalue.is_number_integer()) refuse();
                    } else {
                        refuse();
                    }
                }
            } else {
                refuse();
            }
        }
        json result = handle("patchChannel", {{"ch", ch}, {"patch", patch}});
        strip_channel_secrets(result);
        return result;
    }
    if (method == "setRecording") return handle(method, {{"ch", ch}, {"enabled", params.at("enabled").get<bool>()}});
    return handle(method, {{"ch", ch}});
}

json Engine::state_locked() {
    json channels = json::array();
    for (const auto& c : config_.channels) {
        const WorkerSnapshot w = workers_[size_t(c.id - 1)]->snapshot();
        json j = {
            {"id", c.id},
            {"name", c.name},
            {"enabled", c.enabled},
            {"vcam", c.vcam},
            {"source", c.source.protocol == "rtmp"
                           ? json{{"protocol", "rtmp"}, {"mode", c.source.mode}, {"app", c.source.app}}
                           : json{{"protocol", "srt"}, {"mode", c.source.mode}, {"host", c.source.host}, {"port", c.source.port}}},
            {"worker",
             {{"state", c.enabled && !ffmpeg_ok_ ? "unavailable" : worker_state_name(w.state)},
              {"pid", w.pid},
              {"restarts", w.restarts},
              {"uptimeSec", w.uptime_sec},
              {"lastEvent", message_json(w.last_event)}}},
        };
        if (w.has_metrics) {
            const auto& m = w.metrics;
            j["video"] = {{"state", video_state_name(m.video_state)},
                          {"connected", m.connected != 0},
                          {"connections", m.connections},
                          {"peer", m.peer},
                          {"codec", m.codec},
                          {"width", m.width},
                          {"height", m.height},
                          {"hwDecode", m.hw_decode != 0},
                          {"bitrateMbps", m.bitrate_mbps},
                          {"decodeFps", m.decode_fps},
                          {"outputFps", m.output_fps},
                          {"delayMs", m.video_delay_ms},
                          {"droppedLate", m.dropped_late},
                          {"droppedQueue", m.dropped_queue},
                          {"decodeErrors", m.decode_errors},
                          {"rejectedSenders", w.rejected_senders},  // 今の送出元が送っている間に来て断った接続 (累計)
                          {"playoutRestarts", w.playout_restarts},  // 映像が遅延に追いつけず時間軸を作り直した回数 (累計)
                          {"lastError", message_json(m.last_error)}};
            if (c.source.protocol == "srt") {
                j["srt"] = {{"latencyMs", m.srt_latency_ms},
                            {"rttMs", m.srt_rtt_ms},
                            {"rcvBufMs", m.srt_rcv_buf_ms},
                            {"recvMbps", m.srt_recv_mbps},
                            {"lost", m.srt_lost},
                            {"retrans", m.srt_retrans},
                            {"dropped", m.srt_dropped},
                            {"configuredLatencyMs", c.source.latency_ms}};
                // latency の推奨値 (受信状況から。0 = 計測中)
                j["srt"]["recommend"] = {{"latencyMs", m.srt_rec_latency_ms}, {"multiplier", m.srt_rec_multiplier},
                                         {"rttMs", m.srt_rec_rtt_ms},         {"lossPct", m.srt_rec_loss_pct},
                                         {"drops", m.srt_rec_drops},          {"windowSec", m.srt_rec_window_sec}};
            } else if (c.source.mode == "push") {
                j["tcp"] = {{"rttMs", m.tcp_rtt_ms}, {"retransBytes", m.tcp_retrans_bytes}};
            }
            j["audioIn"] = {{"peakDb", {m.audio_peak_l_db, m.audio_peak_r_db}},
                            {"delayMs", m.audio_delay_ms},
                            {"avOffsetMs", m.av_offset_ms},
                            {"gaps", m.audio_gaps}};
            static const char* rec_states[] = {"off", "waiting", "recording", "error"};
            j["record"] = {{"state", rec_states[std::min<uint32_t>(m.rec_state, 3)]},
                           {"file", m.rec_file},
                           {"seconds", m.rec_seconds},  // 録画を始めてからの実時間
                           // 録画ファイルの中の位置 (ファイルの時間軸で、最後に書いたパケットの時刻)。途切れていた時間を含まない
                           {"position", double(w.rec_position_us) / 1e6},
                           {"bytes", m.rec_bytes},
                           {"dropped", m.rec_dropped},
                           {"error", message_json(m.rec_error)}};
        }
        j["audioOut"] = audio_.channel_status(c.id);
        channels.push_back(j);
    }
    const WorkerSnapshot r = rtmpd_->snapshot();
    json rtmp = {{"state", worker_state_name(r.state)},
                 {"pid", r.pid},
                 {"restarts", r.restarts},
                 {"uptimeSec", r.uptime_sec},
                 {"lastEvent", message_json(r.last_event)},
                 {"port", config_.general.rtmp_port}};
    return {{"channels", channels},
            {"rtmpServer", rtmp},
            {"audioDevices", audio_.devices_status()},
            {"audioDeviceChanges", audio_device_changes()},  // WASAPI のデバイスの増減の回数 (変わったら画面が一覧を読み直す)
            {"configRevision", config_revision_},  // 設定を変えた回数 (変わったら画面が設定を読み直す。受信口からの変更も画面に出す)
            {"ffmpeg", {{"ok", ffmpeg_ok_}, {"message", message_json(ffmpeg_message_)}}}};
}

}  // namespace denpachan::engine

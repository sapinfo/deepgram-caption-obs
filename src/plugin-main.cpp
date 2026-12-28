/*
 * Deepgram Captions for OBS
 * Real-time speech-to-text captions using Deepgram Nova-3 API
 *
 * Audio capture → Deepgram WebSocket → Real-time caption display
 *
 * Threads:
 *  - UI / hotkey: start, stop, test, update, destroy. Serialized by control_mutex.
 *  - WebSocket: message callbacks. Read only the session snapshot, never settings.
 *  - Audio: audio_capture_callback. Unregistered before the websocket is destroyed.
 *  - Tick: keepalive, finalize on audio gaps, clearing captions nobody else will clear.
 */

#include <obs-module.h>
#include <media-io/audio-resampler.h>
#include <plugin-support.h>

#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXSocketTLSOptions.h>
#include <nlohmann/json.hpp>

#ifdef __APPLE__
#include <Security/Security.h>
#endif

#include <string>
#include <memory>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <sstream>

using json = nlohmann::json;

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

#ifndef DEEPGRAM_LISTEN_URL
#define DEEPGRAM_LISTEN_URL "wss://api.deepgram.com/v1/listen"
#endif

static constexpr int TICK_INTERVAL_MS = 250;
// Deepgram asks for a KeepAlive every 3-5s while no audio is being sent
static constexpr int64_t KEEPALIVE_INTERVAL_MS = 4000;
// Deepgram cannot detect the end of speech without audio (muted or stopped source),
// so ask for the pending transcript once audio has been missing for this long
static constexpr int64_t AUDIO_GAP_FINALIZE_MS = 1000;
// Unanswered pings are the only sign of a connection that dropped silently (Wi-Fi loss, sleep)
static constexpr int PING_INTERVAL_SECS = 5;

// Settings copied at session start, so the WebSocket thread never reads
// strings the UI thread may be rewriting
struct session_config {
	std::string api_key;
	std::string language{"ko"};
	std::string model{"nova-3"};
	bool smart_format{true};
	bool punctuate{true};
	bool interim_results{true};
	int endpointing_ms{300};
	int utterance_end_ms{1000};

	// Nova-3 features
	std::string keyterms; // newline-separated list
	bool diarize{false};
	bool profanity_filter{false};
	std::string redact_mode; // "off", "numbers", "pci", "ssn", "all"
	bool numerals{false};
	bool filler_words{false};
	bool detect_entities{false};
	bool mip_opt_out{false};
};

// Written by the UI thread, read by the WebSocket and tick threads: guarded by style_mutex
struct text_style {
	int font_size{48};
	std::string font_face{"Apple SD Gothic Neo"};
	std::string font_style{"Regular"};
	int font_flags{0};
	uint32_t color1{0xFFFFFFFF}; // ABGR (OBS internal format)
	uint32_t color2{0xFFFFFFFF};
	bool outline{false};
	bool drop_shadow{false};
	int custom_width{0};
	bool word_wrap{false};
};

// ─── Source data structure ───
struct deepgram_caption_data {
	obs_source_t *source{nullptr};
	obs_source_t *text_source{nullptr};

	// Hotkey
	obs_hotkey_id hotkey_id{OBS_INVALID_HOTKEY_ID};

	// Serializes start/stop/test/update/destroy (UI thread vs hotkey thread)
	std::mutex control_mutex;

	// Current settings (control_mutex) and the running session's copy of them
	session_config settings;
	std::string audio_source_name;
	session_config session;

	std::mutex style_mutex;
	text_style style;

	// WebSocket. The connection test has its own so it can never touch a live session.
	std::unique_ptr<ix::WebSocket> websocket;
	std::unique_ptr<ix::WebSocket> test_websocket;
	std::atomic<bool> test_running{false};
	std::atomic<bool> connected{false};
	std::atomic<bool> captioning{false};
	std::atomic<bool> stopping{false};

	// Audio capture (OBS project SR -> 16kHz mono s16le)
	obs_source_t *audio_source{nullptr};
	audio_resampler_t *resampler{nullptr};
	std::atomic<int64_t> last_send_ms{0};  // audio, KeepAlive or Finalize
	std::atomic<int64_t> last_audio_ms{0}; // audio only

	// Tick thread
	std::thread tick_thread;
	std::mutex tick_mutex;
	std::condition_variable tick_cv;
	bool tick_stop{false};

	// Caption state (text_mutex)
	std::mutex text_mutex;
	std::string final_buffer;
	int utterance_count{0};
	int last_speaker{-1};        // speaker label tracking across interim updates
	bool utterance_open{false};  // transcript received, end of speech not seen yet
	bool caption_visible{false}; // a transcript (not a status message) is on screen
	int64_t last_text_ms{0};
};

static int64_t steady_now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

// ─── URL encode helper (RFC 3986 unreserved chars only) ───
static std::string url_encode(const std::string &value)
{
	std::string out;
	out.reserve(value.size() * 3);
	for (unsigned char c : value) {
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
			out += static_cast<char>(c);
		} else {
			char buf[4];
			snprintf(buf, sizeof(buf), "%%%02X", c);
			out += buf;
		}
	}
	return out;
}

// ─── Trim whitespace (including \r for CRLF inputs) ───
static void trim_inplace(std::string &s)
{
	while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
		s.erase(s.begin());
	while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
		s.pop_back();
}

#ifdef __APPLE__
// IXWebSocket's mbedTLS backend can only read the system trust store on Windows,
// so export the keychain root certificates once and hand them over as an in-memory CA.
static const std::string &macos_root_ca_pem()
{
	static const std::string pem = [] {
		std::string out;
		CFArrayRef anchors = nullptr;
		if (SecTrustCopyAnchorCertificates(&anchors) != errSecSuccess || !anchors)
			return out;
		CFDataRef data = nullptr;
		if (SecItemExport(anchors, kSecFormatPEMSequence, 0, nullptr, &data) == errSecSuccess && data) {
			out.assign(reinterpret_cast<const char *>(CFDataGetBytePtr(data)),
				   (size_t)CFDataGetLength(data));
			CFRelease(data);
		}
		CFRelease(anchors);
		return out;
	}();
	return pem;
}
#endif

static void configure_tls(ix::WebSocket *ws)
{
#ifdef __APPLE__
	const std::string &pem = macos_root_ca_pem();
	if (pem.empty()) {
		obs_log(LOG_WARNING, "Could not load keychain root certificates, TLS will fail");
		return;
	}
	ix::SocketTLSOptions tls;
	tls.caFile = pem; // IXWebSocket treats PEM content as an in-memory CA
	ws->setTLSOptions(tls);
#else
	(void)ws; // Windows: system certificate store, Linux: OpenSSL default paths
#endif
}

// ─── Update text display ───
static void update_text_display(deepgram_caption_data *data, const char *text)
{
	if (!data->text_source)
		return;

	text_style st;
	{
		std::lock_guard<std::mutex> lock(data->style_mutex);
		st = data->style;
	}

	obs_data_t *font = obs_data_create();
	obs_data_set_string(font, "face", st.font_face.c_str());
	obs_data_set_int(font, "size", st.font_size);
	obs_data_set_string(font, "style", st.font_style.c_str());
	obs_data_set_int(font, "flags", st.font_flags);

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "text", text);
	obs_data_set_obj(s, "font", font);

#ifdef _WIN32
	// text_gdiplus properties
	obs_data_set_int(s, "color", st.color1);
	obs_data_set_int(s, "opacity", 100);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_int(s, "outline_size", 4);
	obs_data_set_int(s, "outline_color", 0x000000);
	obs_data_set_int(s, "outline_opacity", 100);
	if (st.custom_width > 0) {
		obs_data_set_bool(s, "extents", true);
		obs_data_set_int(s, "extents_cx", st.custom_width);
		// GDI+ uses the extents as the exact source size, so 0 renders nothing:
		// reserve a fixed three-line box
		obs_data_set_int(s, "extents_cy", (int)(st.font_size * 1.4 * 3));
		obs_data_set_bool(s, "extents_wrap", st.word_wrap);
	} else {
		obs_data_set_bool(s, "extents", false);
	}
#else
	// text_ft2_source_v2 properties
	obs_data_set_int(s, "color1", st.color1);
	obs_data_set_int(s, "color2", st.color2);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_bool(s, "drop_shadow", st.drop_shadow);
	obs_data_set_int(s, "custom_width", st.custom_width);
	obs_data_set_bool(s, "word_wrap", st.word_wrap);
#endif

	obs_source_update(data->text_source, s);

	obs_data_release(font);
	obs_data_release(s);
}

// ─── Audio capture callback ───
// Uses OBS's audio_resampler to convert the project's actual SR/layout
// to 16kHz mono int16 with proper anti-aliasing, instead of naive 3:1 decimation.
static void audio_capture_callback(void *param, obs_source_t *, const struct audio_data *audio,
				   bool muted)
{
	auto *data = static_cast<deepgram_caption_data *>(param);

	if (!data->captioning || !data->connected || !data->websocket || muted)
		return;
	if (!data->resampler || !audio->data[0] || audio->frames == 0)
		return;

	uint8_t *output[MAX_AV_PLANES] = {0};
	uint32_t out_frames = 0;
	uint64_t ts_offset = 0;
	bool ok = audio_resampler_resample(data->resampler, output, &out_frames, &ts_offset,
					   reinterpret_cast<const uint8_t *const *>(audio->data),
					   audio->frames);
	if (!ok || out_frames == 0 || !output[0])
		return;

	data->websocket->sendBinary(std::string(reinterpret_cast<const char *>(output[0]),
						out_frames * sizeof(int16_t)));
	int64_t now = steady_now_ms();
	data->last_send_ms = now;
	data->last_audio_ms = now;
}

// The helpers below require text_mutex.

static void show_caption(deepgram_caption_data *data, std::string text)
{
	trim_inplace(text);
	update_text_display(data, text.c_str());
	data->caption_visible = true;
	data->last_text_ms = steady_now_ms();
}

// End of speech: log the finished line. It stays on screen until it is replaced or cleared.
static void finish_utterance(deepgram_caption_data *data)
{
	trim_inplace(data->final_buffer);
	if (!data->final_buffer.empty()) {
		data->utterance_count++;
		obs_log(LOG_INFO, "[Utterance %d] %s", data->utterance_count, data->final_buffer.c_str());
	}
	data->final_buffer.clear();
	data->utterance_open = false;
}

static void clear_caption(deepgram_caption_data *data)
{
	finish_utterance(data);
	data->last_speaker = -1;
	data->caption_visible = false;
	update_text_display(data, "");
}

static void reset_caption_state(deepgram_caption_data *data)
{
	data->final_buffer.clear();
	data->last_speaker = -1;
	data->utterance_open = false;
	data->caption_visible = false;
}

// ─── Handle Deepgram response message ───
static void handle_deepgram_message(deepgram_caption_data *data, const std::string &msg_str)
{
	try {
		json resp = json::parse(msg_str);

		std::string msg_type = resp.value("type", "");

		// Metadata message at connection start
		if (msg_type == "Metadata") {
			obs_log(LOG_INFO, "Deepgram session started (request_id: %s)",
				resp.value("request_id", "").c_str());
			return;
		}

		// UtteranceEnd: speaker finished speaking
		if (msg_type == "UtteranceEnd") {
			std::lock_guard<std::mutex> lock(data->text_mutex);
			clear_caption(data);
			return;
		}

		// SpeechStarted event
		if (msg_type == "SpeechStarted") {
			return;
		}

		// Error response
		if (msg_type == "Error" || resp.contains("err_code")) {
			// "description" is the documented field, the others are legacy
			std::string err = "Unknown error";
			for (const char *key : {"description", "err_msg", "message"}) {
				if (resp.contains(key) && resp[key].is_string()) {
					err = resp[key];
					break;
				}
			}
			obs_log(LOG_ERROR, "Deepgram error: %s", err.c_str());
			update_text_display(data, ("Error: " + err).c_str());
			return;
		}

		// Main transcription results
		if (msg_type != "Results")
			return;

		auto channel = resp.value("channel", json::object());
		auto alternatives = channel.value("alternatives", json::array());
		if (alternatives.empty())
			return;

		std::string transcript = alternatives[0].value("transcript", "");
		bool is_final = resp.value("is_final", false);
		// A result flushed by Finalize ends the utterance too
		bool speech_final = resp.value("speech_final", false) || resp.value("from_finalize", false);

		std::lock_guard<std::mutex> lock(data->text_mutex);

		// Diarization: rebuild transcript with [S1]/[S2] labels when speaker changes
		if (data->session.diarize) {
			auto words = alternatives[0].value("words", json::array());
			if (!words.empty()) {
				std::string labeled;
				int prev = data->last_speaker;
				for (auto &w : words) {
					int sp = w.value("speaker", 0);
					std::string token = w.value("punctuated_word",
								   w.value("word", std::string()));
					if (token.empty())
						continue;
					if (sp != prev) {
						if (!labeled.empty())
							labeled += " ";
						labeled += "[S" + std::to_string(sp + 1) + "] ";
						prev = sp;
					} else if (!labeled.empty()) {
						labeled += " ";
					}
					labeled += token;
				}
				if (!labeled.empty()) {
					transcript = labeled;
					if (is_final)
						data->last_speaker = prev;
				}
			}
		}

		if (!transcript.empty())
			data->utterance_open = true;

		if (is_final) {
			if (!transcript.empty()) {
				if (!data->final_buffer.empty())
					data->final_buffer += " ";
				data->final_buffer += transcript;
				show_caption(data, data->final_buffer);
			}
			// The closing result can have an empty transcript when the words were
			// already finalized, so this must not depend on the transcript
			if (speech_final)
				finish_utterance(data);
		} else if (!transcript.empty() && data->session.interim_results) {
			show_caption(data, data->final_buffer + " " + transcript);
		}

	} catch (const std::exception &e) {
		obs_log(LOG_WARNING, "JSON parse error: %s", e.what());
	}
}

// ─── Tick thread ───
static void tick_loop(deepgram_caption_data *data)
{
	int64_t finalized_gap = -1; // last_audio_ms of the gap already finalized (one per gap)

	std::unique_lock<std::mutex> tick_lock(data->tick_mutex);
	while (!data->tick_stop) {
		data->tick_cv.wait_for(tick_lock, std::chrono::milliseconds(TICK_INTERVAL_MS));
		if (data->tick_stop)
			break;

		int64_t now = steady_now_ms();
		int64_t last_audio = data->last_audio_ms;
		int64_t audio_gap = now - last_audio;
		bool finalize = false;
		{
			std::lock_guard<std::mutex> lock(data->text_mutex);
			finalize = data->utterance_open && audio_gap >= AUDIO_GAP_FINALIZE_MS &&
				   finalized_gap != last_audio;

			// UtteranceEnd is derived from audio, so it never comes during a gap
			int64_t hold = data->session.utterance_end_ms;
			if (data->caption_visible && audio_gap >= AUDIO_GAP_FINALIZE_MS + hold &&
			    now - data->last_text_ms >= hold)
				clear_caption(data);
		}

		if (!data->connected)
			continue;
		if (finalize) {
			data->websocket->sendText(R"({"type":"Finalize"})");
			data->last_send_ms = now;
			finalized_gap = last_audio;
		} else if (now - data->last_send_ms >= KEEPALIVE_INTERVAL_MS) {
			data->websocket->sendText(R"({"type":"KeepAlive"})");
			data->last_send_ms = now;
		}
	}
}

static void stop_tick_thread(deepgram_caption_data *data)
{
	if (!data->tick_thread.joinable())
		return;
	{
		std::lock_guard<std::mutex> lock(data->tick_mutex);
		data->tick_stop = true;
	}
	data->tick_cv.notify_all();
	data->tick_thread.join();
}

// ─── Discard the connection test (control_mutex held) ───
static void stop_test_connection(deepgram_caption_data *data)
{
	// The destructor joins the run thread, so no callback outlives this call
	data->test_websocket.reset();
	data->test_running = false;
}

// ─── Stop captioning (control_mutex held) ───
static void stop_captioning(deepgram_caption_data *data)
{
	if (!data->captioning)
		return;

	data->stopping = true;
	data->captioning = false;
	data->connected = false;

	// Everything that uses the websocket has to be gone before it is destroyed
	if (data->audio_source) {
		obs_source_remove_audio_capture_callback(data->audio_source, audio_capture_callback,
							 data);
		obs_source_release(data->audio_source);
		data->audio_source = nullptr;
	}
	stop_tick_thread(data);

	if (data->websocket) {
		data->websocket->sendText(R"({"type":"CloseStream"})");
		data->websocket->stop();
		data->websocket.reset();
	}

	if (data->resampler) {
		audio_resampler_destroy(data->resampler);
		data->resampler = nullptr;
	}

	data->stopping = false;
	update_text_display(data, "Deepgram Captions Ready!");
	obs_log(LOG_INFO, "Captioning stopped");
}

// ─── Build Deepgram WebSocket URL with query parameters ───
static std::string build_deepgram_url(const session_config &cfg)
{
	std::string url = DEEPGRAM_LISTEN_URL;
	url += "?model=" + url_encode(cfg.model);
	url += "&language=" + url_encode(cfg.language);
	url += "&encoding=linear16";
	url += "&sample_rate=16000";
	url += "&channels=1";
	url += "&endpointing=" + std::to_string(cfg.endpointing_ms);

	if (cfg.punctuate)
		url += "&punctuate=true";
	if (cfg.smart_format)
		url += "&smart_format=true";

	// Utterance end detection clears the captions and only works with interim results,
	// so always request them. The "Show Interim Results" setting is applied on display.
	url += "&interim_results=true";
	url += "&utterance_end_ms=" + std::to_string(cfg.utterance_end_ms);
	url += "&vad_events=true";

	// Nova-3 / accuracy & formatting features
	if (cfg.diarize)
		url += "&diarize=true";
	if (cfg.profanity_filter)
		url += "&profanity_filter=true";
	if (!cfg.redact_mode.empty() && cfg.redact_mode != "off") {
		if (cfg.redact_mode == "all") {
			url += "&redact=numbers&redact=pci&redact=ssn";
		} else {
			url += "&redact=" + cfg.redact_mode;
		}
	}
	if (cfg.numerals)
		url += "&numerals=true";
	if (cfg.filler_words)
		url += "&filler_words=true";
	if (cfg.detect_entities)
		url += "&detect_entities=true";
	if (cfg.mip_opt_out)
		url += "&mip_opt_out=true";

	// Keyterm prompting (Nova-3 only): newline-separated list, each line -> &keyterm=...
	if (cfg.model.rfind("nova-3", 0) == 0) {
		std::istringstream iss(cfg.keyterms);
		std::string line;
		while (std::getline(iss, line)) {
			trim_inplace(line);
			if (!line.empty())
				url += "&keyterm=" + url_encode(line);
		}
	}

	// Tag requests for dashboard filtering
	url += "&tag=obs-plugin-" + std::string(PLUGIN_VERSION);

	return url;
}

// ─── Connection errors ───
// Bad key, no credit or a rejected parameter: retrying gives the same answer
static bool is_fatal_http_status(int status)
{
	return status >= 400 && status < 500 && status != 408 && status != 429;
}

// The caption is on air, so never show the raw reason: it contains the whole request URL
static std::string connection_error_text(int status)
{
	switch (status) {
	case 400:
		return "Error: Deepgram rejected the settings, check Model and Language (HTTP 400)";
	case 401:
	case 403:
		return "Error: Check the Deepgram API Key (HTTP " + std::to_string(status) + ")";
	case 402:
		return "Error: Deepgram account is out of credit (HTTP 402)";
	default:
		if (status > 0 && status != 101)
			return "Error: Cannot connect to Deepgram (HTTP " + std::to_string(status) + ")";
		return "Error: Cannot connect to Deepgram, check the network";
	}
}

// ─── Start captioning (control_mutex held) ───
static void start_captioning(deepgram_caption_data *data)
{
	if (data->captioning)
		stop_captioning(data);
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	obs_source_t *audio_src = obs_get_source_by_name(data->audio_source_name.c_str());
	if (!audio_src) {
		update_text_display(data, "[Select Audio Source!]");
		return;
	}

	update_text_display(data, "Connecting...");

	{
		std::lock_guard<std::mutex> lock(data->text_mutex);
		reset_caption_state(data);
		data->utterance_count = 0;
	}
	data->session = data->settings;

	// 0. Create resampler matching OBS project audio -> 16kHz mono s16le
	struct obs_audio_info oai = {};
	if (!obs_get_audio_info(&oai)) {
		oai.samples_per_sec = 48000;
		oai.speakers = SPEAKERS_STEREO;
	}

	struct resample_info src_info = {};
	src_info.samples_per_sec = oai.samples_per_sec;
	src_info.format = AUDIO_FORMAT_FLOAT_PLANAR;
	src_info.speakers = oai.speakers;

	struct resample_info dst_info = {};
	dst_info.samples_per_sec = 16000;
	dst_info.format = AUDIO_FORMAT_16BIT;
	dst_info.speakers = SPEAKERS_MONO;

	data->resampler = audio_resampler_create(&dst_info, &src_info);
	if (!data->resampler) {
		obs_log(LOG_ERROR, "Failed to create audio resampler (%u Hz -> 16 kHz)",
			oai.samples_per_sec);
		update_text_display(data, "Error: audio resampler init failed");
		obs_source_release(audio_src);
		return;
	}
	obs_log(LOG_INFO, "Audio resampler: %u Hz (%d ch) -> 16000 Hz mono",
		oai.samples_per_sec, (int)oai.speakers);

	// 1. Setup WebSocket
	data->websocket = std::make_unique<ix::WebSocket>();
	ix::WebSocket *ws = data->websocket.get();
	ws->setUrl(build_deepgram_url(data->session));
	configure_tls(ws);
	ws->setPingInterval(PING_INTERVAL_SECS);

	// Set authorization header
	ix::WebSocketHttpHeaders headers;
	headers["Authorization"] = "Token " + data->session.api_key;
	ws->setExtraHeaders(headers);

	// Auto-reconnect: retry after 3s on disconnect
	ws->enableAutomaticReconnection();
	ws->setMinWaitBetweenReconnectionRetries(3000);
	ws->setMaxWaitBetweenReconnectionRetries(30000);

	ws->setOnMessageCallback([data, ws](const ix::WebSocketMessagePtr &msg) {
		switch (msg->type) {
		case ix::WebSocketMessageType::Open: {
			obs_log(LOG_INFO, "Deepgram WebSocket connected");
			{
				// After a reconnect, words of the lost session must not leak in
				std::lock_guard<std::mutex> lock(data->text_mutex);
				reset_caption_state(data);
				update_text_display(data, "Listening...");
			}
			int64_t now = steady_now_ms();
			data->last_send_ms = now;
			data->last_audio_ms = now;
			data->connected = true;
			break;
		}

		case ix::WebSocketMessageType::Message:
			handle_deepgram_message(data, msg->str);
			break;

		case ix::WebSocketMessageType::Error: {
			int status = msg->errorInfo.http_status;
			obs_log(LOG_ERROR, "WS error: %s (status=%d)", msg->errorInfo.reason.c_str(), status);
			data->connected = false;
			if (is_fatal_http_status(status))
				ws->disableAutomaticReconnection();
			std::lock_guard<std::mutex> lock(data->text_mutex);
			reset_caption_state(data);
			update_text_display(data, connection_error_text(status).c_str());
			break;
		}

		case ix::WebSocketMessageType::Close:
			obs_log(LOG_INFO, "WS closed (code=%d, reason=%s)", msg->closeInfo.code,
				msg->closeInfo.reason.c_str());
			data->connected = false;
			if (!data->stopping && data->captioning) {
				std::string reason = msg->closeInfo.reason.empty()
							    ? "Connection closed"
							    : msg->closeInfo.reason;
				std::lock_guard<std::mutex> lock(data->text_mutex);
				reset_caption_state(data);
				update_text_display(data, reason.c_str());
			}
			break;

		default:
			break;
		}
	});

	// 2. Register audio capture (connected=false so no data sent yet)
	data->audio_source = audio_src;
	obs_source_add_audio_capture_callback(audio_src, audio_capture_callback, data);

	// 3. Enable captioning, then start the threads that depend on it
	data->captioning = true;
	data->tick_stop = false;
	data->tick_thread = std::thread(tick_loop, data);
	ws->start();

	obs_log(LOG_INFO, "Caption started, waiting for connection...");
}

// ─── Test connection (no audio, control_mutex held) ───
static void test_connection(deepgram_caption_data *data)
{
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	update_text_display(data, "Testing connection...");

	data->test_running = true;
	data->test_websocket = std::make_unique<ix::WebSocket>();
	ix::WebSocket *ws = data->test_websocket.get();
	ws->setUrl(build_deepgram_url(data->settings));
	configure_tls(ws);

	ix::WebSocketHttpHeaders headers;
	headers["Authorization"] = "Token " + data->settings.api_key;
	ws->setExtraHeaders(headers);
	ws->disableAutomaticReconnection();

	ws->setOnMessageCallback([data, ws](const ix::WebSocketMessagePtr &msg) {
		switch (msg->type) {
		case ix::WebSocketMessageType::Open:
			// Deepgram checks the key and the parameters during the handshake,
			// so an open connection means both are valid
			update_text_display(data, "Connected OK!");
			obs_log(LOG_INFO, "Test connection: OK");

			// close() does not block. stop() would join this very thread and abort.
			ws->sendText(R"({"type":"CloseStream"})");
			ws->close();
			break;
		case ix::WebSocketMessageType::Error:
			obs_log(LOG_ERROR, "Test connection: %s (status=%d)", msg->errorInfo.reason.c_str(),
				msg->errorInfo.http_status);
			update_text_display(data, connection_error_text(msg->errorInfo.http_status).c_str());
			data->test_running = false;
			break;
		case ix::WebSocketMessageType::Close:
			data->test_running = false;
			break;
		default:
			break;
		}
	});

	ws->start();
}

// Centralized settings -> data loader. Used by create(), update(), button callbacks, and hotkey.
// Caller holds control_mutex (or is create()).
static void load_settings_into_data(deepgram_caption_data *data, obs_data_t *settings)
{
	session_config &cfg = data->settings;
	cfg.api_key = obs_data_get_string(settings, "api_key");
	cfg.language = obs_data_get_string(settings, "language");
	cfg.model = obs_data_get_string(settings, "model");
	data->audio_source_name = obs_data_get_string(settings, "audio_source");
	cfg.smart_format = obs_data_get_bool(settings, "smart_format");
	cfg.punctuate = obs_data_get_bool(settings, "punctuate");
	cfg.interim_results = obs_data_get_bool(settings, "interim_results");
	cfg.endpointing_ms = (int)obs_data_get_int(settings, "endpointing_ms");
	cfg.utterance_end_ms = (int)obs_data_get_int(settings, "utterance_end_ms");

	cfg.keyterms = obs_data_get_string(settings, "keyterms");
	cfg.diarize = obs_data_get_bool(settings, "diarize");
	cfg.redact_mode = obs_data_get_string(settings, "redact_mode");
	cfg.profanity_filter = obs_data_get_bool(settings, "profanity_filter");
	cfg.numerals = obs_data_get_bool(settings, "numerals");
	cfg.filler_words = obs_data_get_bool(settings, "filler_words");
	cfg.detect_entities = obs_data_get_bool(settings, "detect_entities");
	cfg.mip_opt_out = obs_data_get_bool(settings, "mip_opt_out");

	std::lock_guard<std::mutex> lock(data->style_mutex);
	text_style &st = data->style;
	obs_data_t *font_obj = obs_data_get_obj(settings, "font");
	if (font_obj) {
		st.font_face = obs_data_get_string(font_obj, "face");
		st.font_style = obs_data_get_string(font_obj, "style");
		st.font_size = (int)obs_data_get_int(font_obj, "size");
		st.font_flags = (int)obs_data_get_int(font_obj, "flags");
		obs_data_release(font_obj);
	}
	st.color1 = (uint32_t)obs_data_get_int(settings, "color1");
	st.color2 = (uint32_t)obs_data_get_int(settings, "color2");
	st.outline = obs_data_get_bool(settings, "outline");
	st.drop_shadow = obs_data_get_bool(settings, "drop_shadow");
	st.custom_width = (int)obs_data_get_int(settings, "custom_width");
	st.word_wrap = obs_data_get_bool(settings, "word_wrap");
}

static void reload_settings(deepgram_caption_data *data)
{
	obs_data_t *settings = obs_source_get_settings(data->source);
	load_settings_into_data(data, settings);
	obs_data_release(settings);
}

static void toggle_captioning(deepgram_caption_data *data)
{
	reload_settings(data);
	if (data->captioning)
		stop_captioning(data);
	else
		start_captioning(data);
}

// ─── Hotkey: Toggle Start/Stop Caption ───
static void hotkey_toggle_caption(void *private_data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);
	toggle_captioning(data);
}

// ─── Callback functions ───

static const char *deepgram_caption_get_name(void *)
{
	return "Deepgram Captions";
}

static void *deepgram_caption_create(obs_data_t *settings, obs_source_t *source)
{
	auto *data = new deepgram_caption_data();
	data->source = source;

	load_settings_into_data(data, settings);

	obs_data_t *ts = obs_data_create();
	obs_data_set_string(ts, "text", "Deepgram Captions Ready!");
#ifdef _WIN32
	data->text_source = obs_source_create_private("text_gdiplus", "deepgram_text", ts);
#else
	data->text_source = obs_source_create_private("text_ft2_source_v2", "deepgram_text", ts);
#endif
	obs_data_release(ts);

	data->hotkey_id = obs_hotkey_register_source(source, "deepgram_toggle_caption",
						     "Toggle Deepgram Captions", hotkey_toggle_caption,
						     data);

	obs_log(LOG_INFO, "caption source created");
	return data;
}

static void deepgram_caption_destroy(void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	// Unregister first so the hotkey cannot fire into a source being destroyed
	if (data->hotkey_id != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(data->hotkey_id);
	{
		std::lock_guard<std::mutex> lock(data->control_mutex);
		stop_captioning(data);
		stop_test_connection(data);
	}
	if (data->text_source)
		obs_source_release(data->text_source);
	delete data;
}

static void deepgram_caption_update(void *private_data, obs_data_t *settings)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);

	std::lock_guard<std::mutex> lock(data->control_mutex);

	load_settings_into_data(data, settings);

	if (!data->captioning && !data->test_running) {
		if (!data->settings.api_key.empty())
			update_text_display(data, "Deepgram Captions Ready!");
		else
			update_text_display(data, "[Set API Key in Properties]");
	}
}

// ─── Button callbacks ───
static bool on_test_clicked(obs_properties_t *, obs_property_t *, void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	if (data->captioning) {
		obs_log(LOG_INFO, "Test connection ignored: captioning is running");
		return false;
	}

	reload_settings(data);
	test_connection(data);
	return false;
}

static bool on_start_stop_clicked(obs_properties_t *, obs_property_t *property, void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	toggle_captioning(data);
	// Starting can fail (no key, no audio source), so follow the actual state
	obs_property_set_description(property, data->captioning ? "Stop Caption" : "Start Caption");
	return true;
}

// ─── Enumerate audio sources ───
static bool enum_audio_sources(void *param, obs_source_t *source)
{
	auto *list = static_cast<obs_property_t *>(param);
	uint32_t flags = obs_source_get_output_flags(source);
	if (flags & OBS_SOURCE_AUDIO) {
		const char *name = obs_source_get_name(source);
		if (name && strlen(name) > 0)
			obs_property_list_add_string(list, name, name);
	}
	return true;
}

// Properties UI
static obs_properties_t *deepgram_caption_get_properties(void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	obs_properties_t *props = obs_properties_create();

	// API Key
	obs_properties_add_text(props, "api_key", "Deepgram API Key", OBS_TEXT_PASSWORD);

	// Audio source selection
	obs_property_t *audio_list =
		obs_properties_add_list(props, "audio_source", "Audio Source", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(audio_list, "(Select audio source)", "");
	obs_enum_sources(enum_audio_sources, audio_list);

	// Model selection
	obs_property_t *model_list =
		obs_properties_add_list(props, "model", "Model", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(model_list, "Nova-3 (Latest)", "nova-3");
	obs_property_list_add_string(model_list, "Nova-3 General", "nova-3-general");
	obs_property_list_add_string(model_list, "Nova-3 Medical", "nova-3-medical");
	obs_property_list_add_string(model_list, "Nova-2", "nova-2");
	obs_property_list_add_string(model_list, "Nova-2 General", "nova-2-general");
	obs_property_set_long_description(
		model_list,
		"Deepgram transcription model.\n"
		"• Nova-3 (Latest): Best overall accuracy, recommended for most use cases.\n"
		"• Nova-3 Medical: Tuned for medical terminology. Korean and Chinese are not supported.\n"
		"• Nova-2: Previous generation, use only for compatibility.");

	// Language selection
	obs_property_t *lang =
		obs_properties_add_list(props, "language", "Language", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(lang, "Korean", "ko");
	obs_property_list_add_string(lang, "English (US)", "en-US");
	obs_property_list_add_string(lang, "English (UK)", "en-GB");
	obs_property_list_add_string(lang, "Japanese", "ja");
	obs_property_list_add_string(lang, "Chinese (Simplified)", "zh");
	obs_property_list_add_string(lang, "Chinese (Traditional)", "zh-TW");
	obs_property_list_add_string(lang, "Spanish", "es");
	obs_property_list_add_string(lang, "French", "fr");
	obs_property_list_add_string(lang, "German", "de");
	obs_property_list_add_string(lang, "Portuguese", "pt");
	obs_property_list_add_string(lang, "Italian", "it");
	obs_property_list_add_string(lang, "Dutch", "nl");
	obs_property_list_add_string(lang, "Russian", "ru");
	obs_property_list_add_string(lang, "Hindi", "hi");
	obs_property_list_add_string(lang, "Multilingual (Auto)", "multi");
	obs_property_set_long_description(
		lang,
		"Target language for transcription.\n"
		"Use 'Multilingual (Auto)' for mixed-language content (Nova-3 only).");

	// Transcription options
	obs_property_t *p_smart = obs_properties_add_bool(props, "smart_format", "Smart Format");
	obs_property_set_long_description(
		p_smart,
		"Applies formatting like capitalization, numerals, dates, times, and "
		"currency to improve readability. Recommended: ON.");

	obs_property_t *p_punct = obs_properties_add_bool(props, "punctuate", "Punctuation");
	obs_property_set_long_description(
		p_punct,
		"Adds punctuation marks (periods, commas, question marks) to the transcript.\n"
		"Recommended: ON.");

	obs_property_t *p_interim =
		obs_properties_add_bool(props, "interim_results", "Show Interim Results");
	obs_property_set_long_description(
		p_interim,
		"Shows real-time partial transcripts as you speak, before segments are "
		"finalized.\nRecommended: ON for live captioning (lower perceived latency).");

	// Endpointing sensitivity
	obs_property_t *p_endpoint = obs_properties_add_int_slider(
		props, "endpointing_ms", "Endpointing (ms)", 100, 1000, 50);
	obs_property_set_long_description(
		p_endpoint,
		"Silence duration (ms) before Deepgram finalizes a speech segment.\n"
		"Lower = shorter caption segments, higher = longer accumulated text.\n"
		"\n"
		"Recommended:\n"
		"• 100-200ms: Continuous speech (sermons, lectures) — prevents screen overflow\n"
		"• 300ms: General conversation (default)\n"
		"• 500-1000ms: Short Q&A, when you want fewer segment breaks");

	// Utterance end (buffer clear gap)
	obs_property_t *p_utter = obs_properties_add_int_slider(
		props, "utterance_end_ms", "Utterance End (ms)", 1000, 5000, 100);
	obs_property_set_long_description(
		p_utter,
		"Silence gap (ms) after the last finalized word that triggers an "
		"UtteranceEnd event,\nwhich clears the caption buffer. Minimum 1000ms "
		"(Deepgram spec).\n"
		"\n"
		"Recommended:\n"
		"• 1000ms: Fast buffer clear for sermons/lectures (default)\n"
		"• 1500-2000ms: General use, keeps utterance on screen longer\n"
		"• 3000-5000ms: When you want long lines to persist");

	// ─── Nova-3 Accuracy & Formatting ───

	obs_property_t *p_keyterms =
		obs_properties_add_text(props, "keyterms", "Keyterms (one per line)", OBS_TEXT_MULTILINE);
	obs_property_set_long_description(
		p_keyterms,
		"Nova-3 Keyterm Prompting: boost recognition accuracy for proper nouns, "
		"product names, jargon, or rare phrases.\n"
		"One keyterm per line. Multi-word phrases are supported (e.g., \"Deepgram Nova\").\n"
		"\n"
		"Limits:\n"
		"• Up to 100 keyterms\n"
		"• 500 tokens total across all keyterms\n"
		"• Nova-3 only (not sent when a Nova-2 model is selected)\n"
		"\n"
		"Use for: speaker names, brand names, technical terms, city/place names.");

	obs_property_t *p_diarize = obs_properties_add_bool(props, "diarize", "Speaker Diarization");
	obs_property_set_long_description(
		p_diarize,
		"Identify different speakers and prefix captions with [S1], [S2], etc.\n"
		"Useful for interviews, panels, and multi-speaker recordings.\n"
		"Streaming mode returns speaker numbers only (no confidence).");

	obs_property_t *p_redact = obs_properties_add_list(props, "redact_mode", "Redact Sensitive Info",
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p_redact, "Off", "off");
	obs_property_list_add_string(p_redact, "Numbers", "numbers");
	obs_property_list_add_string(p_redact, "PCI (credit cards)", "pci");
	obs_property_list_add_string(p_redact, "SSN", "ssn");
	obs_property_list_add_string(p_redact, "All (numbers + PCI + SSN)", "all");
	obs_property_set_long_description(
		p_redact,
		"Replace sensitive information in the transcript with placeholders.\n"
		"Recommended for live broadcasts that may expose callers' account info.");

	obs_property_t *p_prof =
		obs_properties_add_bool(props, "profanity_filter", "Profanity Filter");
	obs_property_set_long_description(
		p_prof, "Mask profanity with asterisks. Useful for broadcast compliance.");

	obs_property_t *p_num = obs_properties_add_bool(props, "numerals", "Numerals");
	obs_property_set_long_description(
		p_num,
		"Render spoken numbers as digits (e.g., \"twenty three\" -> \"23\"). "
		"Independent of Smart Format.");

	obs_property_t *p_filler = obs_properties_add_bool(props, "filler_words", "Keep Filler Words");
	obs_property_set_long_description(
		p_filler,
		"Include disfluencies like \"um\", \"uh\" in the transcript. "
		"English only. Turn OFF (default) for cleaner captions.");

	obs_property_t *p_ent =
		obs_properties_add_bool(props, "detect_entities", "Detect Entities");
	obs_property_set_long_description(
		p_ent, "Identify named entities (people, places, organizations) in the transcript.");

	obs_property_t *p_mip =
		obs_properties_add_bool(props, "mip_opt_out", "Opt out of Model Improvement");
	obs_property_set_long_description(
		p_mip,
		"Prevent Deepgram from using your audio for model training. "
		"Enable for sensitive or private content.");

	// ─── Text Style ───

	// Font selection (system font dialog)
	obs_properties_add_font(props, "font", "Font");

	// Text color
	obs_properties_add_color(props, "color1", "Text Color");
	obs_properties_add_color(props, "color2", "Text Color 2 (Gradient)");

	// Text effects
	obs_properties_add_bool(props, "outline", "Outline");
	obs_properties_add_bool(props, "drop_shadow", "Drop Shadow");

	// Text layout
	obs_properties_add_int(props, "custom_width", "Custom Text Width (0=auto)", 0, 4096, 1);
	obs_properties_add_bool(props, "word_wrap", "Word Wrap");

	// Buttons
	obs_properties_add_button(props, "test_connection", "Test Connection", on_test_clicked);

	const char *btn_text = (data && data->captioning) ? "Stop Caption" : "Start Caption";
	obs_properties_add_button(props, "start_stop", btn_text, on_start_stop_clicked);

	return props;
}

static void deepgram_caption_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "api_key", "");
	obs_data_set_default_string(settings, "language", "ko");
	obs_data_set_default_string(settings, "model", "nova-3");
	obs_data_set_default_string(settings, "audio_source", "");
	obs_data_set_default_bool(settings, "smart_format", true);
	obs_data_set_default_bool(settings, "punctuate", true);
	obs_data_set_default_bool(settings, "interim_results", true);
	obs_data_set_default_int(settings, "endpointing_ms", 300);
	obs_data_set_default_int(settings, "utterance_end_ms", 1000);

	// Nova-3 feature defaults
	obs_data_set_default_string(settings, "keyterms", "");
	obs_data_set_default_bool(settings, "diarize", false);
	obs_data_set_default_string(settings, "redact_mode", "off");
	obs_data_set_default_bool(settings, "profanity_filter", false);
	obs_data_set_default_bool(settings, "numerals", false);
	obs_data_set_default_bool(settings, "filler_words", false);
	obs_data_set_default_bool(settings, "detect_entities", false);
	obs_data_set_default_bool(settings, "mip_opt_out", false);

	// Font defaults (obs_data_t object)
	obs_data_t *font_obj = obs_data_create();
#ifdef _WIN32
	obs_data_set_default_string(font_obj, "face", "Malgun Gothic");
#else
	obs_data_set_default_string(font_obj, "face", "Apple SD Gothic Neo");
#endif
	obs_data_set_default_string(font_obj, "style", "Regular");
	obs_data_set_default_int(font_obj, "size", 48);
	obs_data_set_default_int(font_obj, "flags", 0);
	obs_data_set_default_obj(settings, "font", font_obj);
	obs_data_release(font_obj);

	// Text style defaults
	obs_data_set_default_int(settings, "color1", 0xFFFFFFFF);
	obs_data_set_default_int(settings, "color2", 0xFFFFFFFF);
	obs_data_set_default_bool(settings, "outline", false);
	obs_data_set_default_bool(settings, "drop_shadow", false);
	obs_data_set_default_int(settings, "custom_width", 0);
	obs_data_set_default_bool(settings, "word_wrap", false);
}

static uint32_t deepgram_caption_get_width(void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	return data->text_source ? obs_source_get_width(data->text_source) : 0;
}

static uint32_t deepgram_caption_get_height(void *private_data)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	return data->text_source ? obs_source_get_height(data->text_source) : 0;
}

static void deepgram_caption_video_render(void *private_data, gs_effect_t *)
{
	auto *data = static_cast<deepgram_caption_data *>(private_data);
	if (data->text_source)
		obs_source_video_render(data->text_source);
}

// ─── Source registration ───
static obs_source_info deepgram_caption_source_info = {};

bool obs_module_load(void)
{
	deepgram_caption_source_info.id = "deepgram_caption";
	deepgram_caption_source_info.type = OBS_SOURCE_TYPE_INPUT;
	deepgram_caption_source_info.output_flags = OBS_SOURCE_VIDEO;
	deepgram_caption_source_info.get_name = deepgram_caption_get_name;
	deepgram_caption_source_info.create = deepgram_caption_create;
	deepgram_caption_source_info.destroy = deepgram_caption_destroy;
	deepgram_caption_source_info.update = deepgram_caption_update;
	deepgram_caption_source_info.get_properties = deepgram_caption_get_properties;
	deepgram_caption_source_info.get_defaults = deepgram_caption_get_defaults;
	deepgram_caption_source_info.get_width = deepgram_caption_get_width;
	deepgram_caption_source_info.get_height = deepgram_caption_get_height;
	deepgram_caption_source_info.video_render = deepgram_caption_video_render;

	obs_register_source(&deepgram_caption_source_info);

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}

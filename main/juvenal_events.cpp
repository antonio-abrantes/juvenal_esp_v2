#include "juvenal_events.h"
#include "juvenal_config.h"
#include "juvenal_face_neutral.h"
#include "juvenal_speaker.h"
#include "juvenal_web.h"
#include "juvenal_ws.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <new>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

namespace {
constexpr size_t MESSAGE_LIMIT = 2048;
constexpr int64_t SECOND = 1000000;
constexpr int HEARTBEAT_SECONDS = 30;
constexpr int OFFER_MS = 5000;

struct Frame {
    char text[MESSAGE_LIMIT + 1];
    size_t length;
};

struct Connection {
    Frame incoming{};
    Frame messages[2]{};
    std::atomic<unsigned> written{0}, read{0};
    std::atomic<bool> connected{false}, failed{false};
    size_t frame_length = 0, frame_used = 0;
    bool message_open = false;
};

struct Reservation {
    char job[33]{}, offer[33]{};
    int64_t deadline = 0;
    int64_t visible_until = 0;
    int expression = -1;
    bool audio = false, proceed = false;
};

std::atomic<SemaphoreHandle_t> connection_lock{nullptr};
JuvenalEventState (*get_state)();
bool (*reserve_phase)();
void (*activate_phase)();
void (*release_phase)();
std::atomic<const char *> status{"unavailable"}, last_result{"none"};
char recent_jobs[8][33]{};
unsigned next_recent;

void remember(const char *job)
{
    std::strcpy(recent_jobs[next_recent], job);
    next_recent = (next_recent + 1) % (sizeof(recent_jobs) / sizeof(recent_jobs[0]));
}

void on_socket(void *context, esp_event_base_t, int32_t id, void *argument)
{
    auto &socket = *static_cast<Connection *>(context);
    if (id == WEBSOCKET_EVENT_CONNECTED) {
        socket.connected.store(true);
        return;
    }
    if (id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED ||
        id == WEBSOCKET_EVENT_FINISH || id == WEBSOCKET_EVENT_ERROR) {
        socket.connected.store(false);
        socket.failed.store(true);
        return;
    }
    if (id != WEBSOCKET_EVENT_DATA || !argument || socket.failed.load()) return;
    const auto &data = *static_cast<const esp_websocket_event_data_t *>(argument);
    if (data.op_code >= 8) return;
    if (data.data_len < 0 || data.payload_len < 0 || data.payload_offset < 0) {
        socket.failed.store(true);
        return;
    }
    if (data.payload_offset == 0) {
        if (!socket.message_open && data.op_code == 1) {
            socket.message_open = true;
            socket.incoming.length = 0;
        } else if (!socket.message_open || data.op_code != 0) {
            socket.failed.store(true);
            return;
        }
        socket.frame_length = data.payload_len;
        socket.frame_used = 0;
    }
    const size_t bytes = data.data_len;
    if (!socket.message_open || static_cast<size_t>(data.payload_offset) != socket.frame_used ||
        socket.frame_used + bytes > socket.frame_length || socket.incoming.length + bytes > MESSAGE_LIMIT) {
        socket.failed.store(true);
        return;
    }
    if (bytes) std::memcpy(socket.incoming.text + socket.incoming.length, data.data_ptr, bytes);
    socket.incoming.length += bytes;
    socket.frame_used += bytes;
    if (socket.frame_used == socket.frame_length && data.fin) {
        socket.message_open = false;
        const unsigned written = socket.written.load();
        if (written - socket.read.load() == 2 || !socket.incoming.length ||
            std::memchr(socket.incoming.text, 0, socket.incoming.length)) {
            socket.failed.store(true);
            return;
        }
        socket.incoming.text[socket.incoming.length] = 0;
        socket.messages[written % 2] = socket.incoming;
        socket.written.store(written + 1);
    }
}

bool keys(const cJSON *object, std::initializer_list<const char *> expected)
{
    if (!cJSON_IsObject(object) || cJSON_GetArraySize(object) != static_cast<int>(expected.size())) return false;
    for (const auto *key : expected) {
        if (!cJSON_GetObjectItemCaseSensitive(object, key)) return false;
    }
    return true;
}

const char *string(const cJSON *object, const char *key)
{
    const auto *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

int integer(const cJSON *object, const char *key, int max)
{
    const auto *item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= 1 && item->valuedouble <= max)) return 0;
    const int value = static_cast<int>(item->valuedouble);
    return value == item->valuedouble ? value : 0;
}

bool hex_id(const char *value)
{
    return std::strlen(value) == 32 && std::strspn(value, "0123456789abcdef") == 32;
}

bool send(esp_websocket_client_handle_t client, const char *event, const char *payload)
{
    char message[768];
    const int size = std::snprintf(message, sizeof(message),
        "{\"protocol_version\":1,\"event\":\"%s\",\"payload\":%s}", event, payload);
    return size > 0 && static_cast<size_t>(size) < sizeof(message) &&
        esp_websocket_client_send_text(client, message, size, pdMS_TO_TICKS(500)) == size;
}

bool send_hello(esp_websocket_client_handle_t client)
{
    char payload[600];
    size_t used = std::snprintf(payload, sizeof(payload),
        "{\"device_id\":\"%s\",\"notifications\":true,\"playback\":%s,"
        "\"playback_buffer_bytes\":16384,\"expressions\":[",
        JUVENAL_WS_DEVICE_ID, juvenal_speaker_configured() ? "true" : "false");
    for (unsigned i = 0; const char *name = juvenal_face_expression_name(i); ++i) {
        if (used >= sizeof(payload)) return false;
        used += std::snprintf(payload + used, sizeof(payload) - used, "%s\"%s\"", i ? "," : "", name);
    }
    constexpr char end[] = "],\"default_expression\":\"neutral\"}";
    if (used + sizeof(end) > sizeof(payload)) return false;
    std::memcpy(payload + used, end, sizeof(end));
    return send(client, "device.hello", payload);
}

bool send_status(esp_websocket_client_handle_t client, const char *phase)
{
    char payload[96];
    std::snprintf(payload, sizeof(payload), "{\"state\":\"%s\",\"speaker_available\":%s}",
                  phase, juvenal_speaker_configured() ? "true" : "false");
    return send(client, "device.status", payload);
}

bool accept_offer(esp_websocket_client_handle_t client, const cJSON *payload, Reservation &reservation)
{
    const char *job = string(payload, "job_id"), *offer = string(payload, "offer_id");
    const char *kind = string(payload, "kind"), *expression = string(payload, "expression");
    const int remaining = integer(payload, "remaining_ms", 86400000);
    const bool notification = !std::strcmp(kind, "notification");
    if (!keys(payload, {"job_id", "offer_id", "kind", "expression", "remaining_ms", "offer_timeout_ms"}) ||
        !hex_id(job) || !hex_id(offer) || !remaining || reservation.deadline ||
        integer(payload, "offer_timeout_ms", OFFER_MS) != OFFER_MS ||
        (!notification && std::strcmp(kind, "reaction"))) return false;

    const int64_t deadline = esp_timer_get_time() + std::min(OFFER_MS, remaining) * 1000LL;
    const char *reason = nullptr;
    const int expression_id = juvenal_face_expression_id(expression);
    if (expression_id < 0) reason = "unsupported";
    else if (!juvenal_web_events_enabled() || !get_state().can_connect ||
             (notification && !juvenal_speaker_configured())) reason = "not_ready";
    else {
        for (const auto &recent : recent_jobs) {
            if (!std::strcmp(job, recent)) {
                reason = "not_ready";
                break;
            }
        }
        if (!reason && !reserve_phase()) reason = "busy";
    }
    char reply[128];
    if (reason) {
        last_result.store(reason);
        std::snprintf(reply, sizeof(reply), "{\"job_id\":\"%s\",\"offer_id\":\"%s\",\"reason\":\"%s\"}",
                      job, offer, reason);
        return send(client, "notification.deferred", reply);
    }
    std::strcpy(reservation.job, job);
    std::strcpy(reservation.offer, offer);
    reservation.deadline = deadline;
    reservation.expression = expression_id;
    reservation.audio = notification;
    status.store("reserved");
    std::snprintf(reply, sizeof(reply), "{\"job_id\":\"%s\",\"offer_id\":\"%s\"}", job, offer);
    return send_status(client, "notification") && send(client, "notification.accepted", reply);
}

bool handle(esp_websocket_client_handle_t client, const cJSON *root, bool &ready,
            int &last_ping, int64_t &last_heartbeat, Reservation &reservation)
{
    const auto *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    if (!keys(root, {"protocol_version", "event", "payload"}) ||
        integer(root, "protocol_version", 1) != 1 || !cJSON_IsObject(payload)) return false;
    const char *event = string(root, "event");
    if (!ready) {
        if (std::strcmp(event, "control.ready") ||
            !keys(payload, {"connection_id", "heartbeat_seconds", "events_enabled"}) ||
            !hex_id(string(payload, "connection_id")) ||
            integer(payload, "heartbeat_seconds", HEARTBEAT_SECONDS) != HEARTBEAT_SECONDS ||
            !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "events_enabled"))) return false;
        const auto state = get_state();
        if (!state.can_connect || !send_status(client, state.phase)) return false;
        ready = true;
        status.store("online");
        last_heartbeat = esp_timer_get_time();
        return true;
    }
    if (!std::strcmp(event, "control.ping")) {
        const int sequence = integer(payload, "sequence", 2147483647);
        if (!keys(payload, {"sequence"}) || sequence <= last_ping) return false;
        last_ping = sequence;
        last_heartbeat = esp_timer_get_time();
        char reply[40];
        std::snprintf(reply, sizeof(reply), "{\"sequence\":%d}", sequence);
        return send(client, "control.pong", reply);
    }
    if (!std::strcmp(event, "notification.offer")) return accept_offer(client, payload, reservation);
    if (!std::strcmp(event, "notification.proceed")) {
        if (!keys(payload, {"job_id", "offer_id"}) || !reservation.deadline || reservation.proceed ||
            std::strcmp(string(payload, "job_id"), reservation.job) ||
            std::strcmp(string(payload, "offer_id"), reservation.offer)) return false;
        reservation.proceed = true;
        if (!reservation.audio) {
            activate_phase();
            remember(reservation.job);
            juvenal_face_expression_set(reservation.expression, true);
            reservation.deadline = esp_timer_get_time() + 2 * SECOND +
                                   static_cast<int64_t>(juvenal_face_reaction_duration_ms(reservation.expression)) * 1000;
        }
        return true;
    }
    if (std::strcmp(event, "notification.release") ||
        !keys(payload, {"job_id", "offer_id", "result"}) || !reservation.deadline || reservation.proceed ||
        std::strcmp(string(payload, "job_id"), reservation.job) ||
        std::strcmp(string(payload, "offer_id"), reservation.offer)) return false;
    const char *result = string(payload, "result");
    if (!std::strcmp(result, "control_confirmed")) last_result.store("control_confirmed");
    else if (!std::strcmp(result, "expired")) last_result.store("expired");
    else if (!std::strcmp(result, "deferred")) last_result.store("busy");
    else return false;
    reservation.deadline = 0;
    release_phase();
    status.store("online");
    return send_status(client, get_state().phase);
}

bool poll_reaction(esp_websocket_client_handle_t client, Reservation &reservation, int64_t now)
{
    if (!reservation.proceed || reservation.audio) return true;
    if (!reservation.visible_until && juvenal_face_expression_presented())
        reservation.visible_until = now +
            static_cast<int64_t>(juvenal_face_reaction_duration_ms(reservation.expression)) * 1000;
    const bool completed = reservation.visible_until && now >= reservation.visible_until;
    if (!completed && now < reservation.deadline) return true;
    char reply[128];
    std::snprintf(reply, sizeof(reply), "{\"job_id\":\"%s\",\"offer_id\":\"%s\",\"result\":\"%s\"}",
                  reservation.job, reservation.offer, completed ? "completed" : "failed");
    juvenal_face_expression_set(-1, false);
    reservation = {};
    release_phase();
    last_result.store(completed ? "completed" : "reaction_failed");
    status.store("online");
    return send(client, "notification.finished", reply) && send_status(client, get_state().phase);
}

bool run(const char *base, bool tls, Reservation &reservation)
{
    auto *socket = new (std::nothrow) Connection;
    if (!socket) {
        last_result.store("control_no_memory");
        return false;
    }
    char url[264], authorization[224];
    std::snprintf(url, sizeof(url), "%s/control", base);
    std::snprintf(authorization, sizeof(authorization),
                  "Authorization: Bearer %s\r\nX-Juvenal-Events-Delivery: 1\r\n", JUVENAL_WS_DEVICE_TOKEN);
    esp_websocket_client_config_t config = {};
    config.uri = url;
    config.headers = authorization;
    config.disable_auto_reconnect = true;
    config.disable_pingpong_discon = true;
    config.ping_interval_sec = 3600;
    config.network_timeout_ms = 1000;
    config.buffer_size = 1024;
    config.task_stack = 6144;
    if (tls) config.crt_bundle_attach = esp_crt_bundle_attach;
    auto client = esp_websocket_client_init(&config);
    bool ready = false;
    if (client && esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, on_socket, socket) == ESP_OK &&
        esp_websocket_client_start(client) == ESP_OK) {
        status.store("connecting");
        const int64_t connect_deadline = esp_timer_get_time() + 5 * SECOND;
        int64_t last_heartbeat = 0;
        int last_ping = 0;
        bool hello = false;
        while (!socket->failed.load() && !(reservation.proceed && reservation.audio)) {
            char effective[256];
            juvenal_web_get_ws_url(effective, sizeof(effective));
            const auto state = get_state();
            if ((!reservation.proceed && (!juvenal_web_events_enabled() || std::strcmp(base, effective))) ||
                (!state.can_connect && !(reservation.deadline && !std::strcmp(state.phase, "notification")))) {
                break;
            }
            const int64_t now = esp_timer_get_time();
            if (!poll_reaction(client, reservation, now)) break;
            if ((!ready && now >= connect_deadline) ||
                (ready && now - last_heartbeat >= 3 * HEARTBEAT_SECONDS * SECOND) ||
                (reservation.deadline && now >= reservation.deadline)) {
                last_result.store("control_timeout");
                break;
            }
            if (!hello && socket->connected.load()) {
                if (!send_hello(client)) {
                    last_result.store("control_send_failed");
                    break;
                }
                hello = true;
            }
            const unsigned read = socket->read.load();
            if (read != socket->written.load()) {
                const auto &frame = socket->messages[read % 2];
                auto *root = cJSON_ParseWithLengthOpts(frame.text, frame.length + 1, nullptr, true);
                socket->read.store(read + 1);
                const bool valid = handle(client, root, ready, last_ping, last_heartbeat, reservation);
                cJSON_Delete(root);
                if (!valid) {
                    last_result.store("control_message_failed");
                    break;
                }
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (socket->failed.load() && juvenal_web_events_enabled() && get_state().can_connect)
            last_result.store("control_disconnected");
    } else {
        last_result.store("control_open_failed");
    }
    if (reservation.deadline && !(reservation.proceed && reservation.audio)) {
        if (reservation.proceed) juvenal_face_expression_set(-1, false);
        release_phase();
    }
    // Evita um handshake de fechamento quando a voz ou o WAV já assumiram o dispositivo.
    if (client && socket->connected.load() && !socket->failed.load() && get_state().can_connect)
        esp_websocket_client_close(client, pdMS_TO_TICKS(100));
    if (client) esp_websocket_client_destroy(client);
    delete socket;
    return ready;
}

void worker(void *argument)
{
    const auto lock = static_cast<SemaphoreHandle_t>(argument);
    char base[256], previous[256]{};
    unsigned backoff = 1;
    int64_t retry_at = 0;
    bool clock_started = JUVENAL_AUTO_TRANSPORT_WS;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(100));
        const bool enabled = juvenal_web_events_enabled();
        const auto state = get_state();
        if (!enabled || !state.can_connect) {
            status.store(enabled ? (std::strcmp(state.phase, "idle") ? "busy" : "waiting") : "disabled");
            retry_at = 0;
            backoff = 1;
            if (!enabled) vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        juvenal_web_get_ws_url(base, sizeof(base));
        if (!juvenal_ws_valid_config(base)) {
            status.store("missing_config");
            continue;
        }
        const bool tls = !std::strncmp(base, "wss://", 6);
        if (tls && std::time(nullptr) < 1704067200) {
            if (!clock_started) {
                esp_sntp_config_t clock = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                clock_started = true;
                esp_netif_sntp_init(&clock);
            }
            status.store("waiting_clock");
            continue;
        }
        if (std::strcmp(base, previous)) {
            std::strcpy(previous, base);
            retry_at = 0;
            backoff = 1;
        }
        if (esp_timer_get_time() < retry_at) continue;
        xSemaphoreTake(lock, portMAX_DELAY);
        Reservation reservation;
        bool ready = false;
        if (juvenal_web_events_enabled() && get_state().can_connect) ready = run(base, tls, reservation);
        xSemaphoreGive(lock);
        if (reservation.proceed && reservation.audio) {
            activate_phase();
            status.store("playing");
            bool played = false;
            if (juvenal_ws_notify(base, reservation.job, reservation.offer, reservation.expression)) {
                while (juvenal_ws_active()) vTaskDelay(pdMS_TO_TICKS(50));
                if (juvenal_ws_notification_started()) remember(reservation.job);
                played = juvenal_ws_notification_played();
            }
            last_result.store(played ? "played" : "notification_failed");
            release_phase();
        }
        status.store("waiting");
        if (ready) backoff = 1;
        retry_at = esp_timer_get_time() + backoff * SECOND + esp_random() % 250000;
        backoff = std::min(backoff * 2, 30U);
    }
}
}

void juvenal_events_init(JuvenalEventState (*state)(), bool (*reserve)(), void (*activate)(), void (*release)())
{
    get_state = state;
    reserve_phase = reserve;
    activate_phase = activate;
    release_phase = release;
    status.store(juvenal_web_events_enabled() ? "waiting" : "disabled");
}

void juvenal_events_start_if_enabled()
{
    static TaskHandle_t task = nullptr;
    static bool attempted = false;
    if (task) return;
    if (!juvenal_web_events_enabled()) {
        attempted = false;
        status.store("disabled");
        return;
    }
    if (attempted || !get_state().can_connect) return;
    char base[256];
    juvenal_web_get_ws_url(base, sizeof(base));
    if (!juvenal_ws_valid_config(base)) {
        status.store("missing_config");
        return;
    }
    attempted = true;
    auto lock = connection_lock.load();
    if (!lock) {
        lock = xSemaphoreCreateMutex();
        connection_lock.store(lock);
    }
    if (!lock || xTaskCreate(worker, "juvenal_events", 5120, lock, 3, &task) != pdPASS) {
        status.store("unavailable");
        last_result.store("control_no_memory");
        ESP_LOGW("JUVENAL_EVENTS", "Sem RAM para a tarefa de controle");
    }
}

void juvenal_events_yield_to_audio()
{
    const auto lock = connection_lock.load();
    // O controle opcional pode ainda estar fechando um socket lento. A voz tem precedência.
    if (lock && xSemaphoreTake(lock, pdMS_TO_TICKS(200)) == pdTRUE)
        xSemaphoreGive(lock);
}

const char *juvenal_events_status() { return status.load(); }
const char *juvenal_events_last_result() { return last_result.load(); }

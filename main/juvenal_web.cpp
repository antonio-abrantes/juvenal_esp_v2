/* Juvenal Visual v0.3 - painel Web local autenticado.
 * Sem TLS embarcado: APENAS LAN privada. Nunca publicar porta 80.
 * Os endpoints mutaveis exigem X-Juvenal-UI: 1 para reduzir CSRF.
 */
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cctype>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "cJSON.h"
#include "juvenal_config.h"
#include "juvenal_web.h"
#include "juvenal_speaker.h"
#include "juvenal_ws.h"
#include "juvenal_events.h"
#include "juvenal_led.h"
#include "juvenal_face_neutral.h"

extern const uint8_t juvenal_web_html_start[] asm("_binary_juvenal_web_html_start");

namespace {
static const char *TAG = "JUVENAL_WEB";
static constexpr size_t URL_MAX = 255;
static char s_url[URL_MAX + 1] = {};
static char s_ws_url[URL_MAX + 1] = {};
static std::atomic<unsigned> s_ws_revision{0}, s_ws_saved{0};
static std::atomic<bool> s_events_enabled{JUVENAL_EVENTS_ENABLED};
static std::atomic<unsigned> s_events_revision{0}, s_events_saved{0}, s_events_attempted{0};
static SemaphoreHandle_t s_url_mutex = nullptr;
static httpd_handle_t s_server = nullptr;
static std::atomic<unsigned> s_volume_revision{0}, s_volume_saved{0};
static constexpr unsigned MIC_GAIN_MIN = 50, MIC_GAIN_DEFAULT = 160, MIC_GAIN_MAX = 250;
static std::atomic<unsigned> s_mic_gain{MIC_GAIN_DEFAULT};
static std::atomic<unsigned> s_mic_revision{0}, s_mic_saved{0};
static std::atomic<unsigned> s_sleep_revision{0}, s_sleep_saved{0};
static TickType_t s_volume_attempt;
static esp_err_t s_routes_error = ESP_OK;

static bool valid_url(const char *url)
{
    if (!url) return false;
    const size_t len = std::strlen(url);
    if (len < 12 || len > URL_MAX) return false;
    if (std::strncmp(url,"https://",8) && std::strncmp(url,"http://",7)) return false;
    const char *host = std::strstr(url,"://");
    if (!host || !host[3] || host[3]=='/' || host[3]==' ' ) return false;
    for (const char *p=url;*p;++p)
        if (static_cast<unsigned char>(*p)<=32 || *p=='\x7f' || *p=='\\') return false;
    return true;
}
static void security_headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req,"Cache-Control","no-store, no-cache, must-revalidate");
    httpd_resp_set_hdr(req,"X-Content-Type-Options","nosniff");
    httpd_resp_set_hdr(req,"X-Frame-Options","DENY");
    httpd_resp_set_hdr(req,"Referrer-Policy","no-referrer");
}
static esp_err_t json(httpd_req_t *req, const char *status, const char *body)
{
    security_headers(req);
    httpd_resp_set_status(req,status);
    httpd_resp_set_type(req,"application/json; charset=utf-8");
    return httpd_resp_sendstr(req,body);
}
static esp_err_t error(httpd_req_t *req,const char *status,const char *message)
{
    char buf[190];
    std::snprintf(buf,sizeof(buf),"{\"message\":\"%s\"}",message);
    return json(req,status,buf);
}
static bool constant_time_equals(const char *a,const char *b)
{
    size_t la=std::strlen(a),lb=std::strlen(b);
    size_t n=std::max(la,lb);
    unsigned diff=static_cast<unsigned>(la^lb);
    for(size_t i=0;i<n;i++) {
        unsigned ac=i<la?static_cast<unsigned char>(a[i]):0;
        unsigned bc=i<lb?static_cast<unsigned char>(b[i]):0;
        diff|=ac^bc;
    }
    return diff==0;
}
static bool authenticated(httpd_req_t *req)
{
    char token[220];
    const size_t hlen=httpd_req_get_hdr_value_len(req,"Authorization");
    if(hlen==0 || hlen>=sizeof(token)) goto unauthorized;
    if(httpd_req_get_hdr_value_str(req,"Authorization",token,sizeof(token))!=ESP_OK)
        goto unauthorized;
    {
        char credentials[180];
        const int n=std::snprintf(credentials,sizeof(credentials),"%s:%s",JUVENAL_WEB_USERNAME,JUVENAL_WEB_PASSWORD);
        if(n<=0 || n>=static_cast<int>(sizeof(credentials))) goto unauthorized;
        char base64[260];
        size_t encoded=0;
        if(mbedtls_base64_encode(reinterpret_cast<unsigned char*>(base64),sizeof(base64)-1,
            &encoded,reinterpret_cast<const unsigned char*>(credentials),n)!=0) goto unauthorized;
        base64[encoded]=0;
        char expected[270];
        if(std::snprintf(expected,sizeof(expected),"Basic %s",base64)>=static_cast<int>(sizeof(expected)))
            goto unauthorized;
        if(constant_time_equals(token,expected)) return true;
    }
unauthorized:
    security_headers(req);
    httpd_resp_set_hdr(req,"WWW-Authenticate","Basic realm=\"Juvenal local\", charset=\"UTF-8\"");
    httpd_resp_set_status(req,"401 Unauthorized");
    httpd_resp_set_type(req,"text/plain");
    httpd_resp_sendstr(req,"Autenticacao necessaria");
    return false;
}
static bool valid_mutation(httpd_req_t *req)
{
    char hdr[8];
    return httpd_req_get_hdr_value_str(req,"X-Juvenal-UI",hdr,sizeof(hdr))==ESP_OK &&
           std::strcmp(hdr,"1")==0;
}
static esp_err_t get_home(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    security_headers(req);
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    return httpd_resp_send(req,reinterpret_cast<const char*>(juvenal_web_html_start),HTTPD_RESP_USE_STRLEN);
}
static esp_err_t get_config(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    char url[URL_MAX+1];juvenal_web_get_url(url,sizeof(url));
    cJSON *doc=cJSON_CreateObject();
    if(!doc)return error(req,"500 Internal Server Error","Memoria insuficiente");
    cJSON_AddStringToObject(doc,"url",url);
    char *response=cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    if(!response)return error(req,"500 Internal Server Error","Memoria insuficiente");
    esp_err_t result=json(req,"200 OK",response);
    cJSON_free(response);
    return result;
}
static esp_err_t post_config(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    if(!valid_mutation(req))return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if(req->content_len<=0||req->content_len>450)return error(req,"400 Bad Request","Corpo invalido");
    char body[451];int received=0;
    while(received<req->content_len) {
        int r=httpd_req_recv(req,body+received,req->content_len-received);
        if(r==HTTPD_SOCK_ERR_TIMEOUT)continue;
        if(r<=0)return error(req,"400 Bad Request","Falha ao receber formulario");
        received+=r;
    }
    body[received]=0;
    cJSON *doc=cJSON_Parse(body);
    if(!doc)return error(req,"400 Bad Request","JSON invalido");
    const cJSON *sleep = cJSON_GetObjectItemCaseSensitive(doc, "sleep_timeout_seconds");
    if (sleep) {
        const bool valid = cJSON_IsObject(doc) && doc->child == sleep && !sleep->next &&
            cJSON_IsNumber(sleep) && sleep->valuedouble >= 1 &&
            sleep->valuedouble <= JUVENAL_FACE_SLEEP_TIMEOUT_MAX_SECONDS &&
            std::floor(sleep->valuedouble) == sleep->valuedouble;
        const unsigned seconds = valid ? static_cast<unsigned>(sleep->valuedouble) : 0;
        cJSON_Delete(doc);
        if (!valid)
            return error(req, "400 Bad Request", "Tempo de repouso deve ser inteiro entre 1 e 86400 segundos");

        xSemaphoreTake(s_url_mutex, portMAX_DELAY);
        if (seconds != juvenal_face_get_sleep_timeout()) {
            juvenal_face_set_sleep_timeout(seconds);
            s_sleep_revision.fetch_add(1);
        }
        xSemaphoreGive(s_url_mutex);
        return json(req, "200 OK", "{\"message\":\"Tempo de repouso aplicado. Aguarde salvar antes de reiniciar.\"}");
    }
    const cJSON *field=cJSON_GetObjectItemCaseSensitive(doc,"url");
    bool ok=cJSON_IsString(field)&&valid_url(field->valuestring) && juvenal_web_set_url(field->valuestring);
    cJSON_Delete(doc);
    if(!ok)return error(req,"400 Bad Request","URL invalida ou falha ao salvar NVS");
    return json(req,"200 OK","{\"message\":\"Webhook salvo na NVS.\"}");
}
static esp_err_t get_ws_config(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    char effective[URL_MAX + 1]; juvenal_web_get_ws_url(effective, sizeof(effective));
    cJSON *doc = cJSON_CreateObject();
    if (!doc) return error(req,"500 Internal Server Error","Memoria insuficiente");
    cJSON_AddStringToObject(doc,"url",effective);
    cJSON_AddStringToObject(doc,"default_url",juvenal_web_valid_ws_url(JUVENAL_WS_URL) ? JUVENAL_WS_URL : "");
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    cJSON_AddBoolToObject(doc,"override",s_ws_url[0] != 0);
    cJSON_AddBoolToObject(doc,"persisted",s_ws_revision.load() == s_ws_saved.load());
    xSemaphoreGive(s_url_mutex);
    char *body = cJSON_PrintUnformatted(doc); cJSON_Delete(doc);
    if (!body) return error(req,"500 Internal Server Error","Memoria insuficiente");
    const esp_err_t result = json(req,"200 OK",body); cJSON_free(body); return result;
}
static esp_err_t post_ws_config(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    if (!valid_mutation(req)) return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if (req->content_len <= 0 || req->content_len > 400)
        return error(req,"400 Bad Request","Corpo invalido");
    char body[401]; int received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req,body + received,req->content_len - received);
        if (count <= 0) return error(req,"408 Request Timeout","Formulario incompleto");
        received += count;
    }
    body[received] = 0;
    cJSON *doc = cJSON_ParseWithLengthOpts(body, received + 1, nullptr, true);
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(doc,"url");
    const bool valid = cJSON_IsObject(doc) && field && doc->child == field && !field->next &&
        cJSON_IsString(field) && juvenal_web_set_ws_url(field->valuestring);
    cJSON_Delete(doc);
    if (!valid) return error(req,"400 Bad Request","Use ws:// ou wss://host[:porta]/ws/esp, sem token na URL. Vazio restaura padrao.");
    return json(req,"202 Accepted","{\"message\":\"Destino WS aplicado para a proxima conversa. Aguarde salvar antes de reiniciar.\"}");
}
static esp_err_t get_events_config(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    char body[240];
    xSemaphoreTake(s_url_mutex, portMAX_DELAY);
    const bool enabled = s_events_enabled.load();
    const unsigned revision = s_events_revision.load();
    const bool persisted = revision == s_events_saved.load();
    const bool save_failed = !persisted && revision == s_events_attempted.load();
    xSemaphoreGive(s_url_mutex);
    std::snprintf(body, sizeof(body),
        "{\"enabled\":%s,\"persisted\":%s,\"save_failed\":%s,"
        "\"control\":\"%s\",\"last_result\":\"%s\",\"speaker_available\":%s}",
        enabled ? "true" : "false", persisted ? "true" : "false", save_failed ? "true" : "false",
        juvenal_events_status(), juvenal_events_last_result(), juvenal_speaker_configured() ? "true" : "false");
    return json(req, "200 OK", body);
}

static esp_err_t post_events_config(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    if (!valid_mutation(req)) return error(req, "403 Forbidden", "Cabecalho de seguranca ausente");
    if (req->content_len <= 0 || req->content_len > 64)
        return error(req, "400 Bad Request", "Corpo invalido");
    char body[65];
    size_t received = 0;
    while (received < req->content_len) {
        const int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) return error(req, "408 Request Timeout", "Formulario incompleto");
        received += count;
    }
    body[received] = 0;
    cJSON *doc = cJSON_ParseWithLengthOpts(body, received + 1, nullptr, true);
    const auto *field = cJSON_GetObjectItemCaseSensitive(doc, "enabled");
    const bool valid = cJSON_IsObject(doc) && cJSON_IsBool(field) && doc->child == field && !field->next;
    const bool enable = cJSON_IsTrue(field);
    cJSON_Delete(doc);
    if (!valid) return error(req, "400 Bad Request", "Informe enabled como booleano");
    xSemaphoreTake(s_url_mutex, portMAX_DELAY);
    if (s_events_enabled.exchange(enable) != enable || s_events_revision.load() != s_events_saved.load())
        s_events_revision.fetch_add(1);
    xSemaphoreGive(s_url_mutex);
    return json(req, "202 Accepted", "{\"message\":\"Configuracao aplicada. Aguarde salvar antes de reiniciar.\"}");
}

static void mic_gain_status(char *body, size_t size)
{
    xSemaphoreTake(s_url_mutex, portMAX_DELAY);
    std::snprintf(body, size, "{\"percent\":%u,\"min\":%u,\"default\":%u,\"max\":%u,\"persisted\":%s}",
                  s_mic_gain.load(), MIC_GAIN_MIN, MIC_GAIN_DEFAULT, MIC_GAIN_MAX,
                  s_mic_revision.load() == s_mic_saved.load() ? "true" : "false");
    xSemaphoreGive(s_url_mutex);
}

static esp_err_t get_volume(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    char body[256], gain[128];
    mic_gain_status(gain, sizeof(gain));
    xSemaphoreTake(s_url_mutex, portMAX_DELAY);
    std::snprintf(body, sizeof(body), "{\"volume\":%u,\"persisted\":%s,\"mic_gain\":%s}",
                  juvenal_speaker_get_volume(),
                  s_volume_revision.load() == s_volume_saved.load() ? "true" : "false", gain);
    xSemaphoreGive(s_url_mutex);
    return json(req, "200 OK", body);
}
static esp_err_t post_volume(httpd_req_t *req)
{
    if (!authenticated(req)) return ESP_OK;
    if (!valid_mutation(req)) return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if (req->content_len <= 0 || req->content_len > 64)
        return error(req,"400 Bad Request","Corpo invalido");
    char body[65]; int received = 0;
    while (received < req->content_len) {
        int count = httpd_req_recv(req, body + received, req->content_len - received);
        if (count <= 0) return error(req,"408 Request Timeout","Formulario incompleto");
        received += count;
    }
    body[received] = 0;
    cJSON *doc = cJSON_ParseWithLengthOpts(body, received + 1, nullptr, true);
    const cJSON *field = cJSON_IsObject(doc) ? doc->child : nullptr;
    const bool volume = field && field->string && !std::strcmp(field->string, "volume");
    const bool mic_gain = field && field->string && !std::strcmp(field->string, "mic_gain_percent");
    const bool valid = (volume || mic_gain) && !field->next &&
        cJSON_IsNumber(field) && std::isfinite(field->valuedouble) &&
        field->valuedouble >= (volume ? 0 : MIC_GAIN_MIN) &&
        field->valuedouble <= (volume ? 100 : MIC_GAIN_MAX) &&
        std::floor(field->valuedouble) == field->valuedouble;
    const unsigned value = valid ? static_cast<unsigned>(field->valuedouble) : 0;
    cJSON_Delete(doc);
    if (!valid) return error(req,"400 Bad Request","Informe volume de 0 a 100 ou mic_gain_percent de 50 a 250");
    xSemaphoreTake(s_url_mutex, portMAX_DELAY);
    if (volume) {
        if (juvenal_speaker_get_volume() != value) {
            juvenal_speaker_set_volume(value);
            s_volume_revision.fetch_add(1);
        }
    } else if (s_mic_gain.exchange(value) != value) {
        s_mic_revision.fetch_add(1);
    }
    xSemaphoreGive(s_url_mutex);
    // Flash/NVS so entre interacoes; nunca dentro do callback I2S.
    return json(req,"200 OK", volume ?
        "{\"message\":\"Volume aplicado. Sera salvo quando o Juvenal estiver livre.\"}" :
        "{\"message\":\"Ganho ajustado para a proxima escuta.\"}");
}

static esp_err_t post_start(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    if(!valid_mutation(req))return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if(!juvenal_capture_web_start())return error(req,"409 Conflict","Juvenal ocupado. Libere a gravacao anterior.");
    return json(req,"200 OK","{\"message\":\"Gravacao iniciada (maximo 6 segundos).\"}");
}
static esp_err_t post_stop(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    if(!valid_mutation(req))return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if(!juvenal_capture_web_stop())return error(req,"409 Conflict","Nenhuma gravacao manual em andamento");
    return json(req,"200 OK","{\"message\":\"Parada solicitada. Aguarde a finalizacao.\"}");
}
static esp_err_t post_clear(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    if(!valid_mutation(req))return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if(!juvenal_capture_web_clear())return error(req,"409 Conflict","Nao ha gravacao pronta para descartar");
    return json(req,"200 OK","{\"message\":\"Audio apagado. Wake word reativada.\"}");
}
static esp_err_t post_send(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    if(!valid_mutation(req))return error(req,"403 Forbidden","Cabecalho de seguranca ausente");
    if(!juvenal_capture_web_send())return error(req,"409 Conflict","Gravacao ocupada ou sem recursos para criar tarefa de envio");
    return json(req,"202 Accepted","{\"message\":\"Envio iniciado. O resultado aparecera no painel.\"}");
}
static esp_err_t get_status(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    char buf[1152];juvenal_capture_web_status(buf,sizeof(buf));
    const size_t used = std::strlen(buf);
    if (!used || buf[used - 1] != '}') return error(req,"500 Internal Server Error","Status indisponivel");
    char gain[128];
    mic_gain_status(gain, sizeof(gain));
    const int count = std::snprintf(buf + used - 1, sizeof(buf) - used + 1,
        ",\"volume\":%u,\"volume_saved\":%s,\"boot_state\":\"%s\","
        "\"sleep_timeout_seconds\":%u,\"sleep_timeout_saved\":%s,\"mic_gain\":%s}",
        juvenal_speaker_get_volume(),
        s_volume_revision.load() == s_volume_saved.load() ? "true" : "false",
        juvenal_led_state_name(), juvenal_face_get_sleep_timeout(),
        s_sleep_revision.load() == s_sleep_saved.load() ? "true" : "false", gain);
    if (count < 0 || size_t(count) >= sizeof(buf) - used + 1)
        return error(req,"500 Internal Server Error","Status excedeu limite");
    return json(req,"200 OK",buf);
}
static esp_err_t get_audio(httpd_req_t *req)
{
    if(!authenticated(req))return ESP_OK;
    const unsigned char *data=nullptr;size_t size=0;
    if(!juvenal_capture_web_audio(&data,&size))return error(req,"409 Conflict","Nenhum WAV gravado");
    security_headers(req);
    httpd_resp_set_type(req,"audio/wav");
    httpd_resp_set_hdr(req,"Content-Disposition","inline; filename=juvenal.wav");
    for(size_t pos=0;pos<size;) {
        size_t chunk=std::min(static_cast<size_t>(4096),size-pos);
        if(httpd_resp_send_chunk(req,reinterpret_cast<const char*>(data+pos),chunk)!=ESP_OK)
            return ESP_FAIL;
        pos+=chunk;
    }
    return httpd_resp_send_chunk(req,nullptr,0);
}
static esp_err_t add_uri(const char *path,httpd_method_t method,esp_err_t(*cb)(httpd_req_t*), bool required = true)
{
    httpd_uri_t uri={};uri.uri=path;uri.method=method;uri.handler=cb;
    esp_err_t err=httpd_register_uri_handler(s_server,&uri);
    if(err!=ESP_OK) {
        if (required) s_routes_error = err;
        ESP_LOGW(TAG,"Rota %s falhou: %s",path,esp_err_to_name(err));
    }
    return err;
}
} // namespace

extern "C" esp_err_t juvenal_web_init(void)
{
    if(!s_url_mutex)s_url_mutex=xSemaphoreCreateMutex();
    if(!s_url_mutex) {ESP_LOGE(TAG,"Sem RAM para mutex da URL");return ESP_ERR_NO_MEM;}
    std::snprintf(s_url,sizeof(s_url),"%s",JUVENAL_WEBHOOK_URL);
    s_ws_url[0] = 0;
    nvs_handle_t nvs;
    const esp_err_t opened = nvs_open("juvenal_web",NVS_READONLY,&nvs);
    if (opened != ESP_OK && opened != ESP_ERR_NVS_NOT_FOUND) return opened;
    if(opened == ESP_OK) {
        char saved[URL_MAX+1];size_t len=sizeof(saved);
        if(nvs_get_str(nvs,"webhook",saved,&len)==ESP_OK && valid_url(saved))
            std::snprintf(s_url,sizeof(s_url),"%s",saved);
        len = sizeof(saved);
        if (nvs_get_str(nvs,"ws_url",saved,&len) == ESP_OK && juvenal_web_valid_ws_url(saved))
            std::snprintf(s_ws_url,sizeof(s_ws_url),"%s",saved);
        uint8_t saved_events = 0;
        const esp_err_t events_result = nvs_get_u8(nvs, "events_on", &saved_events);
        if (events_result == ESP_OK && saved_events <= 1)
            s_events_enabled.store(saved_events != 0);
        else if (events_result != ESP_ERR_NVS_NOT_FOUND)
            s_events_enabled.store(false);
        uint8_t saved_volume = 100;
        if (nvs_get_u8(nvs, "volume", &saved_volume) == ESP_OK && saved_volume <= 100)
            juvenal_speaker_set_volume(saved_volume);
        uint16_t saved_gain;
        if (nvs_get_u16(nvs, "mic_gain", &saved_gain) == ESP_OK &&
            saved_gain >= MIC_GAIN_MIN && saved_gain <= MIC_GAIN_MAX)
            s_mic_gain.store(saved_gain);
        uint32_t saved_sleep_seconds;
        if (nvs_get_u32(nvs, "sleep_sec", &saved_sleep_seconds) == ESP_OK)
            juvenal_face_set_sleep_timeout(saved_sleep_seconds);
        nvs_close(nvs);
    }
    return ESP_OK;
}
extern "C" void juvenal_web_get_url(char *out,size_t size)
{
    if(!out||size==0)return;
    if(!s_url_mutex){std::snprintf(out,size,"%s",JUVENAL_WEBHOOK_URL);return;}
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    std::snprintf(out,size,"%s",s_url);
    xSemaphoreGive(s_url_mutex);
}
extern "C" bool juvenal_web_valid_ws_url(const char *url)
{
    if (!url || std::strlen(url) > URL_MAX) return false;
    const char *host = !std::strncmp(url,"ws://",5) ? url + 5 :
                       !std::strncmp(url,"wss://",6) ? url + 6 : nullptr;
    if (!host || !host[0]) return false;
    const char *path = std::strchr(host,'/');
    if (!path || path == host || std::strcmp(path,"/ws/esp")) return false;
    const char *port = nullptr;
    const char *host_end = path;
    if (host[0] == '[') {
        const char *close = std::strchr(host,']');
        if (!close || close == host + 1 || close >= path) return false;
        bool colon = false;
        for (const char *p = host + 1; p < close; ++p) {
            if (*p == ':') colon = true;
            else if (!std::isxdigit(static_cast<unsigned char>(*p)) && *p != '.') return false;
        }
        if (!colon) return false;
        if (close + 1 < path) {
            if (close[1] != ':') return false;
            port = close + 2;
        }
    } else {
        const char *colon = std::strchr(host,':');
        if (colon && colon < path) { host_end = colon; port = colon + 1; }
        if (host_end == host) return false;
        for (const char *p = host; p < host_end; ++p)
            if (!std::isalnum(static_cast<unsigned char>(*p)) && *p != '.' && *p != '-') return false;
    }
    if (port) {
        if (port == path || path - port > 5) return false;
        unsigned value = 0;
        for (const char *p = port; p < path; ++p) {
            if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
            value = value * 10 + unsigned(*p - '0');
        }
        if (!value || value > 65535) return false;
    }
    return true;
}
extern "C" void juvenal_web_get_ws_url(char *out,size_t size)
{
    if (!out || !size) return;
    if (!s_url_mutex) { std::snprintf(out,size,"%s",JUVENAL_WS_URL); return; }
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    std::snprintf(out,size,"%s",s_ws_url[0] ? s_ws_url : JUVENAL_WS_URL);
    xSemaphoreGive(s_url_mutex);
}
extern "C" bool juvenal_web_set_ws_url(const char *url)
{
    if (!url || (url[0] && !juvenal_web_valid_ws_url(url)) || !s_url_mutex) return false;
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    if (std::strcmp(s_ws_url,url)) {
        std::snprintf(s_ws_url,sizeof(s_ws_url),"%s",url);
        s_ws_revision.fetch_add(1);
    }
    xSemaphoreGive(s_url_mutex);
    return true;
}
extern "C" bool juvenal_web_set_url(const char *url)
{
    if(!valid_url(url)||!s_url_mutex)return false;
    nvs_handle_t nvs;
    if(nvs_open("juvenal_web",NVS_READWRITE,&nvs)!=ESP_OK)return false;
    esp_err_t err=nvs_set_str(nvs,"webhook",url);
    if(err==ESP_OK)err=nvs_commit(nvs);
    nvs_close(nvs);
    if(err!=ESP_OK)return false;
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    std::snprintf(s_url,sizeof(s_url),"%s",url);
    xSemaphoreGive(s_url_mutex);
    ESP_LOGI(TAG,"Webhook atualizado no painel (NVS)");
    return true;
}
extern "C" esp_err_t juvenal_web_start(void)
{
    if(!s_url_mutex){ESP_LOGE(TAG,"Painel desabilitado: NVS/mutex indisponivel");return ESP_ERR_INVALID_STATE;}
    if(std::strcmp(JUVENAL_WEB_PASSWORD,"COLOQUE_UMA_SENHA_FORTE_AQUI")==0 ||
       std::strlen(JUVENAL_WEB_PASSWORD)<12 || !JUVENAL_WEB_USERNAME[0]) {
        ESP_LOGE(TAG,"Painel web NAO iniciado: configure uma senha de pelo menos 12 caracteres em juvenal_web_credentials.h");
        return ESP_ERR_INVALID_ARG;
    }
    httpd_config_t cfg=HTTPD_DEFAULT_CONFIG();
    cfg.server_port=80;
    cfg.max_uri_handlers=15;
    cfg.stack_size=8192;
    cfg.lru_purge_enable=true;
    cfg.recv_wait_timeout=10;
    cfg.send_wait_timeout=20;
    esp_err_t err=httpd_start(&s_server,&cfg);
    if (err == ESP_ERR_HTTPD_ALLOC_MEM || err == ESP_ERR_HTTPD_TASK) {
        cfg.max_uri_handlers=13;
        err=httpd_start(&s_server,&cfg);
    }
    if(err!=ESP_OK){ESP_LOGE(TAG,"Servidor web falhou: %s",esp_err_to_name(err));return err;}
    add_uri("/",HTTP_GET,get_home);
    add_uri("/api/config",HTTP_GET,get_config);
    add_uri("/api/config",HTTP_POST,post_config);
    add_uri("/api/ws",HTTP_GET,get_ws_config);
    add_uri("/api/ws",HTTP_POST,post_ws_config);
    add_uri("/api/status",HTTP_GET,get_status);
    add_uri("/api/record/start",HTTP_POST,post_start);
    add_uri("/api/record/stop",HTTP_POST,post_stop);
    add_uri("/api/record/clear",HTTP_POST,post_clear);
    add_uri("/api/record/send",HTTP_POST,post_send);
    add_uri("/api/audio",HTTP_GET,get_audio);
    add_uri("/api/volume",HTTP_GET,get_volume);
    add_uri("/api/volume",HTTP_POST,post_volume);
    if (s_routes_error != ESP_OK) { httpd_stop(s_server); s_server = nullptr; return s_routes_error; }
    if (cfg.max_uri_handlers > 13 && add_uri("/api/events",HTTP_GET,get_events_config,false) == ESP_OK &&
        add_uri("/api/events",HTTP_POST,post_events_config,false) != ESP_OK)
        httpd_unregister_uri_handler(s_server, "/api/events", HTTP_GET);
    ESP_LOGI(TAG,"Painel web LAN pronto: HTTP porta 80 (Basic Auth; NAO publicar na Internet)");
    return ESP_OK;
}

extern "C" bool juvenal_web_settings_pending(void)
{
    return s_volume_revision.load() != s_volume_saved.load() || s_ws_revision.load() != s_ws_saved.load() ||
           s_mic_revision.load() != s_mic_saved.load() ||
           s_sleep_revision.load() != s_sleep_saved.load() ||
           s_events_revision.load() != s_events_attempted.load();
}

extern "C" bool juvenal_web_events_enabled(void) { return s_events_enabled.load(); }
extern "C" float juvenal_web_mic_gain_factor(void)
{
    const unsigned gain = s_mic_gain.load(std::memory_order_relaxed);
    return gain == MIC_GAIN_DEFAULT ? 1.6f : gain / 100.0f;
}

static void flush_base_settings()
{
    char ws_url[URL_MAX + 1];
    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    const unsigned revision = s_volume_revision.load();
    const uint8_t value = static_cast<uint8_t>(juvenal_speaker_get_volume());
    const unsigned mic_revision = s_mic_revision.load();
    const uint16_t gain = static_cast<uint16_t>(s_mic_gain.load());
    const unsigned ws_revision = s_ws_revision.load();
    const unsigned sleep_revision = s_sleep_revision.load();
    const uint32_t sleep_seconds = juvenal_face_get_sleep_timeout();
    std::snprintf(ws_url,sizeof(ws_url),"%s",s_ws_url);
    xSemaphoreGive(s_url_mutex);
    const TickType_t now = xTaskGetTickCount();
    if ((revision == s_volume_saved.load() && ws_revision == s_ws_saved.load() &&
         mic_revision == s_mic_saved.load() &&
         sleep_revision == s_sleep_saved.load()) ||
        now - s_volume_attempt < pdMS_TO_TICKS(2000)) return;
    s_volume_attempt = now;
    nvs_handle_t handle;
    esp_err_t result = nvs_open("juvenal_web", NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        if (revision != s_volume_saved.load()) result = nvs_set_u8(handle, "volume", value);
        if (result == ESP_OK && mic_revision != s_mic_saved.load()) {
            result = gain == MIC_GAIN_DEFAULT ? nvs_erase_key(handle, "mic_gain") :
                     nvs_set_u16(handle, "mic_gain", gain);
            if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
        }
        if (result == ESP_OK && ws_revision != s_ws_saved.load()) {
            result = ws_url[0] ? nvs_set_str(handle,"ws_url",ws_url) : nvs_erase_key(handle,"ws_url");
            if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
        }
        if (result == ESP_OK && sleep_revision != s_sleep_saved.load())
            result = nvs_set_u32(handle, "sleep_sec", sleep_seconds);
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result == ESP_OK) {
        s_volume_saved.store(revision); s_ws_saved.store(ws_revision);
        s_mic_saved.store(mic_revision);
        s_sleep_saved.store(sleep_revision);
        ESP_LOGI(TAG,"Configuracao local persistida (volume/ganho/WS/repouso)");
    } else ESP_LOGW(TAG, "Configuracao aplicada; persistencia pendente: %s", esp_err_to_name(result));
}

extern "C" void juvenal_web_flush_settings(void)
{
    if (juvenal_ws_active()) return;
    flush_base_settings();

    xSemaphoreTake(s_url_mutex,portMAX_DELAY);
    const unsigned revision = s_events_revision.load();
    const bool enabled = s_events_enabled.load();
    xSemaphoreGive(s_url_mutex);
    if (revision == s_events_attempted.load()) return;

    nvs_handle_t handle;
    esp_err_t result = nvs_open("juvenal_web", NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = nvs_set_u8(handle, "events_on", enabled ? 1 : 0);
        if (result == ESP_OK) result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result == ESP_OK) s_events_saved.store(revision);
    else ESP_LOGW(TAG, "Opcao de eventos nao persistida: %s", esp_err_to_name(result));
    // Uma falha nos eventos não deve reservar o estado de configuração repetidamente.
    s_events_attempted.store(revision);
}

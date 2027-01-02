/*
 * Wi-Fi access point and HTTP API.
 *
 *   GET    /                     upload + flash page
 *   GET    /api/status           JSON: helper version, flash job, stored parts
 *   GET    /api/bootlog          module output captured after the last flash
 *   PUT    /api/part/<name>      body = binary; name = bootloader | partitions | app
 *                                query: offset=0x10000 (default per part),
 *                                       sha256=<hex> (optional, checked), version=<text>
 *   DELETE /api/parts            forget the stored image
 *   POST   /api/flash            write the stored image into the module (async)
 *   POST   /api/check            connect to the module and restart it, writes nothing (async)
 *   POST   /api/reset            restart the module normally
 *   POST   /api/helper/update    body = helper firmware .bin (self update)
 *
 * The access point is WPA2 with a per-device random password, kept in NVS and
 * printed on the helper's USB console at boot.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "helper.h"

static const char *TAG = "web";

static bool s_running;
static char s_ssid[32];
static char s_pass[16];

static const char INDEX_HTML[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'><title>SOVS helper</title>"
"<style>body{font:16px -apple-system,sans-serif;margin:20px;max-width:560px}"
"@media(prefers-color-scheme:dark){body{background:#111;color:#eee}}"
"fieldset{border:1px solid #8886;border-radius:10px;margin:0 0 14px}"
"button{font-size:16px;padding:8px 14px;border-radius:8px}progress{width:100%}"
"pre{white-space:pre-wrap;font-size:12px;max-height:300px;overflow:auto}</style></head><body>"
"<h2>SOVS helper</h2>"
"<fieldset><legend>1. Upload firmware</legend>"
"<p>From the GitHub release: <b>bootloader.bin</b>, <b>partitions.bin</b> and <b>ovms3.bin</b>. "
"Only ovms3.bin is needed for a normal update.</p>"
"<p>bootloader.bin <input type=file id=bootloader></p>"
"<p>partitions.bin <input type=file id=partitions></p>"
"<p>ovms3.bin <input type=file id=app></p>"
"<p>Version <input id=ver placeholder='e.g. v1.2.0'></p>"
"<button onclick=upload()>Upload</button> <button onclick=clr()>Forget stored image</button>"
"<p><progress id=up max=100 value=0></progress></p></fieldset>"
"<fieldset><legend>2. Flash the module</legend>"
"<button onclick=post('/api/check')>Check connection</button> "
"<button onclick=post('/api/flash')>Flash module</button> "
"<button onclick=post('/api/reset')>Restart module</button>"
"<p><progress id=fl max=100 value=0></progress></p><p id=msg></p></fieldset>"
"<fieldset><legend>Stored image</legend><pre id=parts></pre></fieldset>"
"<fieldset><legend>Module output after the last flash</legend><pre id=log></pre></fieldset>"
"<script>"
"const $=id=>document.getElementById(id);"
"function put(name,file){return new Promise((ok,bad)=>{const x=new XMLHttpRequest();"
"x.open('PUT','/api/part/'+name+'?version='+encodeURIComponent($('ver').value));"
"x.upload.onprogress=e=>$('up').value=e.loaded*100/e.total;"
"x.onload=()=>x.status==200?ok():bad(x.responseText);x.onerror=()=>bad('network error');x.send(file)})}"
"async function upload(){try{for(const n of ['bootloader','partitions','app']){const f=$(n).files[0];"
"if(f){$('msg').textContent='Uploading '+f.name;await put(n,f)}}$('msg').textContent='Upload done'}"
"catch(e){$('msg').textContent='Upload failed: '+e}refresh()}"
"async function post(u){const r=await fetch(u,{method:'POST'});$('msg').textContent=await r.text()}"
"async function clr(){await fetch('/api/parts',{method:'DELETE'});refresh()}"
"async function refresh(){try{const s=await (await fetch('/api/status')).json();"
"$('fl').value=s.percent;if(s.state!='idle')$('msg').textContent=s.state+': '+s.message;"
"$('parts').textContent='helper '+s.helper+'\\n'+Object.entries(s.parts).map(([k,v])=>"
"k+': '+(v?v.size+' bytes @0x'+v.offset.toString(16)+' '+v.version:'-')).join('\\n');"
"if(s.state!='busy')$('log').textContent=await (await fetch('/api/bootlog')).text()}catch(e){}}"
"setInterval(refresh,1500);refresh();"
"</script></body></html>";

static void touched(void)
{
    power_keep_awake(AWAKE_AFTER_HTTP_S);
}

static esp_err_t send_text(httpd_req_t *req, const char *status, const char *text)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, text);
}

static esp_err_t h_index(httpd_req_t *req)
{
    touched();
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, sizeof(INDEX_HTML) - 1);
}

static esp_err_t h_status(httpd_req_t *req)
{
    touched();
    char buf[1024];
    util_status_json(buf, sizeof(buf));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_bootlog(httpd_req_t *req)
{
    touched();
    static char buf[2048];
    size_t n = target_bootlog(buf, sizeof(buf));
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, buf, n);
}

// Reads the request body in chunks and hands each to `sink`. Returns false
// (after sending an error response) when the body is cut off or `sink` fails.
typedef esp_err_t (*sink_fn)(void *ctx, uint32_t offset, const void *data, size_t len);

static bool receive_body(httpd_req_t *req, sink_fn sink, void *ctx)
{
    static char buf[4096];
    size_t remaining = req->content_len, offset = 0;
    int timeouts = 0;
    while (remaining > 0) {
        int n = httpd_req_recv(req, buf, remaining < sizeof(buf) ? remaining : sizeof(buf));
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 5) {
            continue;
        }
        if (n <= 0) {
            send_text(req, "408 Request Timeout", "upload interrupted");
            return false;
        }
        timeouts = 0;
        touched();
        esp_err_t err = sink(ctx, offset, buf, n);
        if (err != ESP_OK) {
            send_text(req, "500 Internal Server Error", esp_err_to_name(err));
            return false;
        }
        offset += n;
        remaining -= n;
    }
    return true;
}

static esp_err_t part_sink(void *ctx, uint32_t offset, const void *data, size_t len)
{
    return store_write(*(part_id_t *)ctx, offset, data, len);
}

static esp_err_t h_part(httpd_req_t *req)
{
    touched();
    const char *name = req->uri + strlen("/api/part/");
    char pname[16] = {0};
    size_t i = 0;
    while (name[i] && name[i] != '?' && i < sizeof(pname) - 1) {
        pname[i] = name[i];
        i++;
    }
    part_id_t id;
    if (!store_part_from_name(pname, &id)) {
        return send_text(req, "404 Not Found", "unknown part");
    }

    uint32_t offset = store_default_offset(id);
    uint8_t sha[32];
    bool have_sha = false;
    char version[32] = {0};
    char query[256];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[80];
        if (httpd_query_key_value(query, "offset", val, sizeof(val)) == ESP_OK) {
            offset = strtoul(val, NULL, 0);
        }
        if (httpd_query_key_value(query, "sha256", val, sizeof(val)) == ESP_OK && val[0]) {
            if (!util_unhex(val, sha, sizeof(sha))) {
                return send_text(req, "400 Bad Request", "bad sha256");
            }
            have_sha = true;
        }
        if (httpd_query_key_value(query, "version", val, sizeof(val)) == ESP_OK) {
            // The value is still URL-encoded; good enough for a label.
            strlcpy(version, val, sizeof(version));
        }
    }

    esp_err_t err = store_begin(id, offset, req->content_len, have_sha ? sha : NULL, version);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_text(req, "409 Conflict", "the module is being flashed");
    } else if (err != ESP_OK) {
        return send_text(req, "400 Bad Request", "size or offset not accepted");
    }
    if (!receive_body(req, part_sink, &id)) {
        store_abort();
        return ESP_OK;
    }
    err = store_end(id);
    if (err == ESP_ERR_INVALID_CRC) {
        return send_text(req, "400 Bad Request", "sha256 does not match");
    } else if (err == ESP_ERR_INVALID_VERSION) {
        return send_text(req, "400 Bad Request", "this is not the right kind of file");
    } else if (err != ESP_OK) {
        return send_text(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return send_text(req, "200 OK", "stored");
}

static esp_err_t h_clear(httpd_req_t *req)
{
    touched();
    if (target_busy()) {
        return send_text(req, "409 Conflict", "the module is being flashed");
    }
    store_clear();
    return send_text(req, "200 OK", "cleared");
}

static esp_err_t h_flash(httpd_req_t *req)
{
    touched();
    esp_err_t err = target_start_flash();
    return err == ESP_OK ? send_text(req, "202 Accepted", "flashing started")
                         : send_text(req, "409 Conflict", "busy");
}

static esp_err_t h_check(httpd_req_t *req)
{
    touched();
    esp_err_t err = target_start_check();
    return err == ESP_OK ? send_text(req, "202 Accepted", "checking the connection")
                         : send_text(req, "409 Conflict", "busy");
}

static esp_err_t h_reset(httpd_req_t *req)
{
    touched();
    esp_err_t err = target_start_reset();
    return err == ESP_OK ? send_text(req, "202 Accepted", "restarting the module")
                         : send_text(req, "409 Conflict", "busy");
}

static esp_err_t ota_sink(void *ctx, uint32_t offset, const void *data, size_t len)
{
    (void)offset;
    return esp_ota_write(*(esp_ota_handle_t *)ctx, data, len);
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static esp_err_t h_helper_update(httpd_req_t *req)
{
    touched();
    if (target_busy()) {
        return send_text(req, "409 Conflict", "the module is being flashed");
    }
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t ota;
    if (next == NULL || esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        return send_text(req, "500 Internal Server Error", "no update slot");
    }
    if (!receive_body(req, ota_sink, &ota)) {
        esp_ota_abort(ota);
        return ESP_OK;
    }
    if (esp_ota_end(ota) != ESP_OK || esp_ota_set_boot_partition(next) != ESP_OK) {
        return send_text(req, "400 Bad Request", "not a valid helper image");
    }
    send_text(req, "200 OK", "helper updated, restarting");
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static void load_password(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_pass);
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) {
        strlcpy(s_pass, "sovs-helper", sizeof(s_pass));
        return;
    }
    if (nvs_get_str(h, "pass", s_pass, &len) != ESP_OK || strlen(s_pass) < 8) {
        static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";   // no 0/o, 1/l/i
        for (int i = 0; i < 12; i++) {
            s_pass[i] = alphabet[esp_random() % (sizeof(alphabet) - 1)];
        }
        s_pass[12] = 0;
        nvs_set_str(h, "pass", s_pass);
        nvs_commit(h);
    }
    nvs_close(h);
}

void web_wifi_credentials(const char **ssid, const char **password)
{
    if (!s_ssid[0]) {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
        snprintf(s_ssid, sizeof(s_ssid), "SOVS-helper-%02X%02X", mac[4], mac[5]);
        load_password();
    }
    *ssid = s_ssid;
    *password = s_pass;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "client connected");
        touched();
    }
}

bool web_running(void)
{
    return s_running;
}

esp_err_t web_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    const char *ssid, *pass;
    web_wifi_credentials(&ssid, &pass);

    esp_netif_create_default_wifi_ap();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    wifi_config_t cfg = {
        .ap = {
            .channel = 6,
            .max_connection = 2,
            .authmode = WIFI_AUTH_WPA2_PSK,
            .pmf_cfg = { .required = false },
        },
    };
    strlcpy((char *)cfg.ap.ssid, ssid, sizeof(cfg.ap.ssid));
    cfg.ap.ssid_len = strlen(ssid);
    strlcpy((char *)cfg.ap.password, pass, sizeof(cfg.ap.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_max_tx_power(WIFI_TX_POWER_QDBM);

    httpd_handle_t server = NULL;
    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.uri_match_fn = httpd_uri_match_wildcard;
    hc.stack_size = 8192;
    hc.recv_wait_timeout = 10;
    hc.max_uri_handlers = 12;
    if (httpd_start(&server, &hc) != ESP_OK) {
        return ESP_FAIL;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",                  .method = HTTP_GET,    .handler = h_index },
        { .uri = "/api/status",        .method = HTTP_GET,    .handler = h_status },
        { .uri = "/api/bootlog",       .method = HTTP_GET,    .handler = h_bootlog },
        { .uri = "/api/part/*",        .method = HTTP_PUT,    .handler = h_part },
        { .uri = "/api/parts",         .method = HTTP_DELETE, .handler = h_clear },
        { .uri = "/api/flash",         .method = HTTP_POST,   .handler = h_flash },
        { .uri = "/api/check",         .method = HTTP_POST,   .handler = h_check },
        { .uri = "/api/reset",         .method = HTTP_POST,   .handler = h_reset },
        { .uri = "/api/helper/update", .method = HTTP_POST,   .handler = h_helper_update },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    s_running = true;
    ESP_LOGI(TAG, "Wi-Fi \"%s\" password \"%s\", open http://192.168.4.1/", ssid, pass);
    return ESP_OK;
}

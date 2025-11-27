// main/hello_world_main.c

#include <string.h>
#include <stdlib.h>   // atof
#include <math.h>     // logf

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "nvs_flash.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "driver/gpio.h"
#include "driver/adc.h"

#include "lwip/inet.h"

#include "htmlCreator.h"

static const char *TAG = "AQUARIO";


#define WIFI_SSID "Joao"
#define WIFI_PASS "karin123"


#define BOMBA_BASICA   GPIO_NUM_25
#define BOMBA_ACIDA    GPIO_NUM_26
#define AQUECEDOR      GPIO_NUM_12
#define RESFRIADOR     GPIO_NUM_14


#define NTC_ADC_CHANNEL    ADC1_CHANNEL_6   // GPIO34
#define NTC_ADC_SAMPLES    32
#define NTC_ADC_MAX        4095.0f

#define NTC_R_SERIES       9700.0f        // resistor fixo ~10k
#define NTC_R0             10000.0f       // NTC 10k @ 25°C
#define NTC_T0_K           298.15f        // 25 em Kelvin
#define NTC_BETA           3380.0f        // MF58 (conforme dados técnicos)

// Tolerâncias para controle
#define PH_TOL       0.10f
#define TEMP_TOL     0.5f

// ---------------------------------------------------

static httpd_handle_t s_server = NULL;

// valores atuais (podem vir de sensores depois)
static float g_phAtual   = 7.0f;
static float g_tempAtual = 20.0f;

// configurações atuais recebidas do front
static float g_idealPh   = 7.0f;
static float g_idealTemp = 25.0f;

// ---------------- GPIO ----------------
static void io_init(void)
{
    gpio_config_t io_conf;
    memset(&io_conf, 0, sizeof(io_conf));

    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pin_bit_mask =
        (1ULL << BOMBA_BASICA) |
        (1ULL << BOMBA_ACIDA)  |
        (1ULL << AQUECEDOR)    |
        (1ULL << RESFRIADOR);
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.pull_up_en   = GPIO_PULLUP_DISABLE;
    io_conf.intr_type    = GPIO_INTR_DISABLE;

    gpio_config(&io_conf);

    // Desliga tudo (relé ativo em LOW -> 1 = desligado)
    gpio_set_level(BOMBA_BASICA, 1);
    gpio_set_level(BOMBA_ACIDA, 1);
    gpio_set_level(AQUECEDOR, 1);
    gpio_set_level(RESFRIADOR, 1);
}

static void handle_ph_action(const char *phAction)
{
    if (phAction == NULL || strlen(phAction) == 0 || strcmp(phAction, "none") == 0) {
        gpio_set_level(BOMBA_BASICA, 1);
        gpio_set_level(BOMBA_ACIDA, 1);
        return;
    }

    if (strcmp(phAction, "addAcid") == 0) {
        // pH alto -> adiciona ácido
        gpio_set_level(BOMBA_ACIDA, 0);
        gpio_set_level(BOMBA_BASICA, 1);
        ESP_LOGI(TAG, "Bomba Ácida acionada (addAcid)");
    } else if (strcmp(phAction, "addBase") == 0) {
        // pH baixo -> adiciona base
        gpio_set_level(BOMBA_BASICA, 0);
        gpio_set_level(BOMBA_ACIDA, 1);
        ESP_LOGI(TAG, "Bomba básica acionada (addBase)");
    } else {
        gpio_set_level(BOMBA_BASICA, 1);
        gpio_set_level(BOMBA_ACIDA, 1);
    }
}

static void handle_temp_action(const char *tempAction)
{
    if (tempAction == NULL || strlen(tempAction) == 0 || strcmp(tempAction, "none") == 0) {
        gpio_set_level(AQUECEDOR, 1);
        gpio_set_level(RESFRIADOR, 1);
        return;
    }

    if (strcmp(tempAction, "heat") == 0) {
        // água fria -> liga aquecedor
        gpio_set_level(AQUECEDOR, 0);
        gpio_set_level(RESFRIADOR, 1);
        ESP_LOGI(TAG, "Aquecedor acionado (heat)");
    } else if (strcmp(tempAction, "cool") == 0) {
        // água quente -> liga resfriador
        gpio_set_level(RESFRIADOR, 0);
        gpio_set_level(AQUECEDOR, 1);
        ESP_LOGI(TAG, "Resfriador acionado (cool)");
    } else {
        gpio_set_level(AQUECEDOR, 1);
        gpio_set_level(RESFRIADOR, 1);
    }
}

// ---------------- NTC: Leitura de temperatura ----------------
static float ntc_read_temperature_c(void)
{
    int adc_raw = 0;

    // média de várias amostras
    for (int i = 0; i < NTC_ADC_SAMPLES; i++) {
        int sample = adc1_get_raw(NTC_ADC_CHANNEL);
        adc_raw += sample;
    }
    adc_raw /= NTC_ADC_SAMPLES;

    // extremos -> provavelmente circuito aberto/curto
    if (adc_raw <= 5 || adc_raw >= 4090) {
        ESP_LOGW(TAG, "Leitura NTC fora da faixa: adc_raw = %d", adc_raw);
        return -100.0f; // valor claramente inválido
    }

    float raw = (float) adc_raw;

    float r_ntc = NTC_R_SERIES * (raw / (NTC_ADC_MAX - raw));

    // Modelo Beta (Steinhart simplificado)
    float ln_ratio = logf(r_ntc / NTC_R0);
    float inv_T = (1.0f / NTC_T0_K) + (ln_ratio / NTC_BETA);
    float temp_k = 1.0f / inv_T;
    float temp_c = temp_k - 273.15f;

    // offset de calibração fino (ajuste na prática se necessário)
    return temp_c - 5.0f
}

static void ntc_task(void *pvParameters)
{
    (void) pvParameters;

    while (1) {
        float temp = ntc_read_temperature_c();

        // faixa razoável pro sensor
        if (temp > -20.0f && temp < 110.0f) {
            g_tempAtual = temp;
        } else {
            ESP_LOGW(TAG, "Temperatura NTC inválida: %.2f °C", temp);
        }

        ESP_LOGI(TAG, "Temperatura NTC: %.2f °C", g_tempAtual);

        vTaskDelay(pdMS_TO_TICKS(2000)); // a cada 2 s
    }
}

static void control_task(void *pvParameters)
{
    (void) pvParameters;

    while (1) {
        float ph        = g_phAtual;
        float temp      = g_tempAtual;
        float idealPh   = g_idealPh;
        float idealTemp = g_idealTemp;

        bool isPhLow  = (ph   < (idealPh   - PH_TOL));
        bool isPhHigh = (ph   > (idealPh   + PH_TOL));
        bool isCold   = (temp < (idealTemp - TEMP_TOL));
        bool isHot    = (temp > (idealTemp + TEMP_TOL));

        // --- Controle de pH ---
        if (isPhLow) {
            // água ácida -> liga bomba de base
            handle_ph_action("addBase");
        } else if (isPhHigh) {
            // água básica -> liga bomba de ácido
            handle_ph_action("addAcid");
        } else {
            // pH dentro da faixa -> desliga bombas
            handle_ph_action("none");
        }

        // --- Controle de temperatura ---
        if (isCold) {
            handle_temp_action("heat");
        } else if (isHot) {
            handle_temp_action("cool");
        } else {
            handle_temp_action("none");
        }

        ESP_LOGI(TAG,
                 "Controle: pH=%.2f (ideal=%.2f), Temp=%.2f°C (ideal=%.2f°C) | "
                 "isPhLow=%d isPhHigh=%d isCold=%d isHot=%d",
                 ph, idealPh, temp, idealTemp,
                 isPhLow, isPhHigh, isCold, isHot);

        vTaskDelay(pdMS_TO_TICKS(2000)); // mesmo período da leitura, pode ajustar se quiser
    }
}

// ---------------- HTTP Handlers ----------------
static esp_err_t root_get_handler(httpd_req_t *req)
{
    // versão em C: chama função global getHTMLPage
    const char *page = getHTMLPage(g_tempAtual, g_phAtual, g_idealPh, g_idealTemp);
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t update_get_handler(httpd_req_t *req)
{
    char query[128];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        ESP_LOGI(TAG, "Query /update (ignorada p/ controle): %s", query);
    } else {
        ESP_LOGI(TAG, "Requisição /update sem query string");
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "Update recebido (controle interno pelo ESP32)", HTTPD_RESP_USE_STRLEN);
}

// /config?param=idealPh&value=6.5
// /config?param=idealTemp&value=24.0
static esp_err_t config_get_handler(httpd_req_t *req)
{
    char query[128];

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        ESP_LOGW(TAG, "Requisição /config sem query string");
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "Faltando parametros", HTTPD_RESP_USE_STRLEN);
    }

    ESP_LOGI(TAG, "Query /config: %s", query);

    char param[32] = {0};
    char value[32] = {0};

    if (httpd_query_key_value(query, "param", param, sizeof(param)) != ESP_OK ||
        httpd_query_key_value(query, "value", value, sizeof(value)) != ESP_OK)
    {
        ESP_LOGW(TAG, "param ou value ausente em /config");
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req, "param e value sao obrigatorios", HTTPD_RESP_USE_STRLEN);
    }

    ESP_LOGI(TAG, "Config update: %s = %s", param, value);

    if (strcmp(param, "idealPh") == 0) {
        g_idealPh = (float) atof(value);
        ESP_LOGI(TAG, "idealPh atualizado para %.3f", g_idealPh);
    } else if (strcmp(param, "idealTemp") == 0) {
        g_idealTemp = (float) atof(value);
        ESP_LOGI(TAG, "idealTemp atualizado para %.3f", g_idealTemp);
    } else {
        ESP_LOGW(TAG, "Parametro de configuracao desconhecido: %s", param);
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "Config atualizada", HTTPD_RESP_USE_STRLEN);
}

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_uri_t root_uri = {
            .uri       = "/",
            .method    = HTTP_GET,
            .handler   = root_get_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t update_uri = {
            .uri       = "/update",
            .method    = HTTP_GET,
            .handler   = update_get_handler,
            .user_ctx  = NULL
        };
        httpd_uri_t config_uri = {
            .uri       = "/config",
            .method    = HTTP_GET,
            .handler   = config_get_handler,
            .user_ctx  = NULL
        };

        httpd_register_uri_handler(server, &root_uri);
        httpd_register_uri_handler(server, &update_uri);
        httpd_register_uri_handler(server, &config_uri);

        ESP_LOGI(TAG, "Servidor HTTP iniciado na porta %d", config.server_port);
    } else {
        ESP_LOGE(TAG, "Falha ao iniciar servidor HTTP");
    }
    return server;
}

// ---------------- Wi-Fi ----------------
static void wifi_event_handler(void* arg,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void* event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi desconectado, tentando reconectar...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *) event_data;
        ESP_LOGI(TAG, "IP obtido: " IPSTR, IP2STR(&event->ip_info.ip));
        if (s_server == NULL) {
            s_server = start_webserver();
        }
    }
}

static void wifi_init_sta(void)
{
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL)
    );
    ESP_ERROR_CHECK(
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL)
    );

    wifi_config_t wifi_config;
    memset(&wifi_config, 0, sizeof(wifi_config));

    strncpy((char*)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strncpy((char*)wifi_config.sta.password, WIFI_PASS, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "wifi_init_sta finalizado");
}

// ---------------- app_main ----------------
void app_main(void)
{
    // NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    io_init();       // configura GPIOs e desliga tudo

    // === ADC para o NTC ===
    adc1_config_width(ADC_WIDTH_BIT_12);
    adc1_config_channel_atten(NTC_ADC_CHANNEL, ADC_ATTEN_DB_11); // até ~3,3V

    // Task que atualiza g_tempAtual lendo o NTC
    xTaskCreate(ntc_task, "ntc_task", 4096, NULL, 5, NULL);
    // Task de controle automático dos relés (bomba ácida/básica e aquecedor/resfriador)
    xTaskCreate(control_task, "control_task", 4096, NULL, 5, NULL);

    // WiFi + servidor HTTP
    wifi_init_sta(); // conecta no WiFi e, ao pegar IP, inicia servidor
}

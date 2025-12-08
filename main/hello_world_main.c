// main/hello_world_main.c

#include <string.h>
#include <stdlib.h>   // atof
#include <math.h>     // logf
#include <stdio.h>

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
#include "esp_adc_cal.h"

#include "owb.h"
#include "owb_rmt.h"
#include "ds18b20.h"

#define ONE_WIRE_GPIO 4
static const char *TAG = "AQUARIO";

// Wi-Fi
#define WIFI_SSID "Joao"
#define WIFI_PASS "karin123"

// GPIOs dos relés
#define BOMBA_BASICA   GPIO_NUM_25
#define BOMBA_ACIDA    GPIO_NUM_26
#define AQUECEDOR      GPIO_NUM_12
#define RESFRIADOR     GPIO_NUM_14

// Config ADC e canal do pH
#define PH_CHANNEL      ADC1_CHANNEL_6
#define ADC_ATTEN       ADC_ATTEN_DB_11
#define ADC_WIDTH_CFG   ADC_WIDTH_BIT_12
#define NUM_SAMPLES     64
#define PH7_VOLTAGE     2.76f
#define PH4_VOLTAGE     3.07f

static esp_adc_cal_characteristics_t adc_chars;

// Tolerâncias para controle
#define PH_TOL       0.30f
#define TEMP_TOL     0.5f

// ---------------------------------------------------

static httpd_handle_t s_server = NULL;

// valores atuais (sensores)
static float g_phAtual   = 7.0f;
static float g_tempAtual = 20.0f;

// configurações atuais recebidas do front
static float g_idealPh   = 7.0f;
static float g_idealTemp = 25.0f;

// ---------------- Conversão pH / Leitura ADC ----------------

float convert_voltage_to_ph(float V)
{
    float slope     = (7.0f - 4.0f) / (PH7_VOLTAGE - PH4_VOLTAGE);
    float intercept = 7.0f - slope * PH7_VOLTAGE;
    return slope * V + intercept;
}

float read_voltage()
{
    uint32_t sum = 0;

    for (int i = 0; i < NUM_SAMPLES; i++) {
        sum += adc1_get_raw(PH_CHANNEL);
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    uint32_t raw = sum / NUM_SAMPLES;

    uint32_t mv = esp_adc_cal_raw_to_voltage(raw, &adc_chars);
    return mv / 1000.0f;
}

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

// ---------------- DS18B20: Leitura de temperatura + pH ----------------

static void ds18b20_task(void *pvParameters)
{
    (void) pvParameters;

    // ---- Inicializa OneWire com RMT ----
    owb_rmt_driver_info rmt_driver_info;
    OneWireBus *owb = owb_rmt_initialize(
        &rmt_driver_info,
        ONE_WIRE_GPIO,
        RMT_CHANNEL_0,
        RMT_CHANNEL_1
    );

    if (!owb) {
        ESP_LOGE(TAG, "Falha ao inicializar OneWire RMT");
        vTaskDelete(NULL);
    }

    owb_use_crc(owb, true);

    // ---- Busca dispositivo ----
    ESP_LOGI(TAG, "Procurando dispositivos OneWire...");
    OneWireBus_SearchState state;
    bool found = false;

    owb_status status = owb_search_first(owb, &state, &found);
    if (status != OWB_STATUS_OK || !found) {
        ESP_LOGE(TAG, "Nenhum DS18B20 encontrado! (status=%d)", status);
        vTaskDelete(NULL);
    }

    OneWireBus_ROMCode rom = state.rom_code;

    ESP_LOGI(TAG,
             "Sensor encontrado! ROM = %02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X",
             rom.bytes[0], rom.bytes[1], rom.bytes[2], rom.bytes[3],
             rom.bytes[4], rom.bytes[5], rom.bytes[6], rom.bytes[7]);

    // ---- Inicializa driver DS18B20 ----
    DS18B20_Info *sensor = ds18b20_malloc();
    ds18b20_init(sensor, owb, rom);
    ds18b20_use_crc(sensor, true);
    ds18b20_set_resolution(sensor, DS18B20_RESOLUTION_12_BIT);

    // Verificação opcional de parasite power
    bool parasitic_power = false;
    ds18b20_check_for_parasite_power(owb, &parasitic_power);
    ESP_LOGI(TAG, "Parasitic power: %s", parasitic_power ? "SIM" : "NAO");

    // ---- Leitura contínua ----
    while (1) {
        float temperature = 0.0f;

        // Inicia a conversão
        if (ds18b20_convert(sensor)) {
            // Aguarda o tempo de conversão
            ds18b20_wait_for_conversion(sensor);

            // Lê a temperatura
            if (ds18b20_read_temp(sensor, &temperature) == DS18B20_OK) {
                ESP_LOGI(TAG, "Temperatura DS18B20 = %.2f °C", temperature);
                g_tempAtual = temperature;
            } else {
                ESP_LOGE(TAG, "Erro ao ler temperatura do DS18B20");
            }
        } else {
            ESP_LOGE(TAG, "Falha ao iniciar conversão no DS18B20");
        }

        // Leitura do pH (ADC)
        float V = read_voltage();
        float pH = convert_voltage_to_ph(V);
        printf("Tensão: %.3f V | pH estimado: %.2f\n", V, pH);
        g_phAtual = pH;

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

// ---------------- Task de controle ----------------

static void control_task(void *pvParameters)
{
    (void) pvParameters;

    const TickType_t two_seconds = pdMS_TO_TICKS(1000);
    const TickType_t one_minute  = pdMS_TO_TICKS(60000);

    // Último momento em que cada bomba foi ligada
    TickType_t last_acid_tick = 0;
    TickType_t last_base_tick = 0;

    while (1) {
        float ph        = g_phAtual;
        float temp      = g_tempAtual;
        float idealPh   = g_idealPh;
        float idealTemp = g_idealTemp;

        bool isPhLow  = (ph   < (idealPh   - PH_TOL));
        bool isPhHigh = (ph   > (idealPh   + PH_TOL));
        bool isCold   = (temp < (idealTemp - TEMP_TOL));
        bool isHot    = (temp > (idealTemp + TEMP_TOL));

        TickType_t now = xTaskGetTickCount();

        // --- Controle de pH: pulsos de 2 s com intervalo de 1 min ---

        if (isPhLow) {
            // água ácida -> precisa de base
            if (now - last_base_tick >= one_minute) {
                ESP_LOGI(TAG, "Dose de BASE: ligando bomba básica por 2 s");
                handle_ph_action("addBase");    // liga bomba básica
                vTaskDelay(two_seconds);        // mantém ligada 2 s
                handle_ph_action("none");       // desliga bombas
                last_base_tick = xTaskGetTickCount();
            } else {
                // ainda no intervalo de espera, garante desligado
                handle_ph_action("none");
            }
        } else if (isPhHigh) {
            // água básica -> precisa de ácido
            if (now - last_acid_tick >= one_minute) {
                ESP_LOGI(TAG, "Dose de ACIDO: ligando bomba ácida por 2 s");
                handle_ph_action("addAcid");    // liga bomba ácida
                vTaskDelay(two_seconds);        // mantém ligada 2 s
                handle_ph_action("none");       // desliga bombas
                last_acid_tick = xTaskGetTickCount();
            } else {
                // ainda no intervalo de espera, garante desligado
                handle_ph_action("none");
            }
        } else {
            // pH dentro da faixa, mantém bombas desligadas
            handle_ph_action("none");
        }

        // --- Controle de temperatura (sem mudança na lógica) ---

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

        // Loop de controle a cada 2 s
        vTaskDelay(pdMS_TO_TICKS(2000));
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

    // Configura ADC para leitura do pH
    adc1_config_width(ADC_WIDTH_CFG);
    adc1_config_channel_atten(PH_CHANNEL, ADC_ATTEN);
    esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN, ADC_WIDTH_CFG, 1100, &adc_chars);

    // Task que atualiza g_tempAtual (DS18B20) e g_phAtual (pH)
    xTaskCreate(ds18b20_task, "ds18b20_task", 4096, NULL, 5, NULL);

    // Task de controle automático dos relés (bomba ácida/básica e aquecedor/resfriador)
    xTaskCreate(control_task, "control_task", 4096, NULL, 5, NULL);

    // WiFi + servidor HTTP
    wifi_init_sta(); // conecta no WiFi e, ao pegar IP, inicia servidor
}

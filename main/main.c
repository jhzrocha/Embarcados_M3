#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"



void app_main(void)
{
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
        vTaskDelay(portMAX_DELAY);
    }

    owb_use_crc(owb, true);

    // ---- Busca dispositivo ----
    ESP_LOGI(TAG, "Procurando dispositivos OneWire...");
    OneWireBus_SearchState state;
    bool found = false;

    owb_status status = owb_search_first(owb, &state, &found);
    if (status != OWB_STATUS_OK || !found) {
        ESP_LOGE(TAG, "Nenhum DS18B20 encontrado! (status=%d)", status);
        vTaskDelay(portMAX_DELAY);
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
        float temperature = 0;

        // inicia a conversão
        if (ds18b20_convert(sensor)) {
            // aguarda o tempo da conversão
            ds18b20_wait_for_conversion(sensor);

            // lê a temperatura
            if (ds18b20_read_temp(sensor, &temperature) == DS18B20_OK) {
                ESP_LOGI(TAG, "Temperatura = %.2f °C", temperature);
            } else {
                ESP_LOGE(TAG, "Erro ao ler temperatura");
            }
        } else {
            ESP_LOGE(TAG, "Falha ao iniciar conversão");
        }

        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "button_input.h"

#include "alerts.h"
#include "board_pins.h"
#include "pgp_handshake_multi.h"
#include "pgp_gap.h"
#include "event_log.h"
#include "led_output.h"
#include "log_tags.h"
#include "settings.h"

static const int CONFIG_GPIO_INPUT_BUTTON0 = BOARD_GPIO_BUTTON;

static void button_input_task(void *pvParameters);
static QueueHandle_t button_input_queue;

static void IRAM_ATTR gpio_isr_handler(void *arg)
{
    uint32_t gpio_num = (uint32_t)arg;
    xQueueSendFromISR(button_input_queue, &gpio_num, NULL);
}

void init_button_input()
{
    // create a queue to handle gpio event from isr
    // use size 1 to drop further button events while a press is being handled in the task
    button_input_queue = xQueueCreate(1, sizeof(uint32_t));

    gpio_config_t io_conf = {};
    // interrupt of rising edge
    io_conf.intr_type = GPIO_INTR_NEGEDGE;
    // bit mask of the pins
    io_conf.pin_bit_mask = (1ULL << CONFIG_GPIO_INPUT_BUTTON0);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = 1;
    gpio_config(&io_conf);

    // install gpio isr service
    gpio_install_isr_service(0);
    // hook isr handler for specific gpio pin
    gpio_isr_handler_add(CONFIG_GPIO_INPUT_BUTTON0, gpio_isr_handler, (void *)CONFIG_GPIO_INPUT_BUTTON0);

    // start gpio task
    xTaskCreate(button_input_task, "button_input", 2048, NULL, 15, NULL);
}

static void button_input_task(void *pvParameters)
{
    uint32_t button_event;

    ESP_LOGI(BUTTON_INPUT_TAG, "task start");

    while (true)
    {
        if (xQueueReceive(button_input_queue, &button_event, portMAX_DELAY))
        {
            ESP_LOGV(BUTTON_INPUT_TAG, "button0 down");

            // debounce
            vTaskDelay(200 / portTICK_PERIOD_MS);
            if (gpio_get_level(CONFIG_GPIO_INPUT_BUTTON0) != 0)
            {
                // not pressed anymore
                continue;
            }

            ESP_LOGD(BUTTON_INPUT_TAG, "button0 pressed");
            show_rgb_event(true, true, true, 200);

            // a sleeping screen: the first press only wakes it
            if (alerts_wake())
            {
                ESP_LOGI(BUTTON_INPUT_TAG, "button -> screen on");
                continue;
            }

            // with open alerts the button means "OK, seen it"
            if (alerts_has_unacked())
            {
                ESP_LOGI(BUTTON_INPUT_TAG, "button -> acknowledge alerts");
                alerts_ack_all();
                continue;
            }

            // otherwise the button switches advertising off / on
            if (pgp_is_advertising())
            {
                ESP_LOGI(BUTTON_INPUT_TAG, "button -> don't advertise");
                event_log_add("BOOT: advertising off");
                pgp_advertise_stop();
                show_rgb_event(false, false, false, 0);
            }
            else if (pgp_open_links() < CONFIG_BT_ACL_CONNECTIONS)
            {
                // not advertising and a link is free: let a phone connect
                ESP_LOGI(BUTTON_INPUT_TAG, "button -> advertise");
                event_log_add("BOOT: advertising on");
                pgp_advertise();
                show_rgb_event(false, false, true, 0);
            }
            else
            {
                ESP_LOGW(BUTTON_INPUT_TAG, "button -> max. BT connections reached");
                show_rgb_event(true, false, false, 200);
            }
        }
    }

    vTaskDelete(NULL);
}
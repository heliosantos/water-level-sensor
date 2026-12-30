// Water level sensor: 8 digital probes -> one percentage over Matter/Thread.
// See REQUIREMENTS.md for the design; IDs such as L4 below refer to it.

#include <inttypes.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_cali_scheme.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_pm.h>
#include <esp_rom_sys.h>
#include <esp_sleep.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/gpio_ll.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <soc/gpio_struct.h>

#include <esp_matter.h>
#include <esp_matter_ota.h>

#include <app/clusters/mode-select-server/supported-modes-manager.h>
#include <app/clusters/ota-requestor/OTARequestorInterface.h>
#include <app/server/CommissioningWindowManager.h>
#include <app/server/Server.h>
#include <app_openthread_config.h>
#include <common_macros.h>
#include <setup_payload/OnboardingCodesUtil.h>

static const char *TAG = "water_level";

using namespace esp_matter;
using namespace chip::app::Clusters;
namespace MS = chip::app::Clusters::ModeSelect;
namespace ps_cluster = esp_matter::cluster::power_source;

// ---------------------------------------------------------------- settings

static const uint32_t kPeriodSecs[] = {1, 10, 60, 600};
static const char *const kPeriodLabels[] = {"1 s", "10 s", "1 min", "10 min"};
constexpr uint8_t kPeriodCount = sizeof(kPeriodSecs) / sizeof(kPeriodSecs[0]);
constexpr uint8_t kDefaultPeriodMode = 2;

#define NVS_NAMESPACE "water_cfg"
#define NVS_KEY_PERIOD "period_s" // stored in seconds, so the table can change

static volatile uint8_t s_period_mode = kDefaultPeriodMode;
static uint16_t s_period_endpoint_id;
static TaskHandle_t s_sensor_task;

static void load_period()
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return; // nothing saved yet
    }
    uint32_t secs = 0;
    if (nvs_get_u32(handle, NVS_KEY_PERIOD, &secs) == ESP_OK) {
        for (uint8_t i = 0; i < kPeriodCount; i++) {
            if (kPeriodSecs[i] == secs) {
                s_period_mode = i;
            }
        }
    }
    nvs_close(handle);
}

static void save_period(uint32_t secs)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS, sampling period not saved");
        return;
    }
    if (nvs_set_u32(handle, NVS_KEY_PERIOD, secs) != ESP_OK || nvs_commit(handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save sampling period");
    }
    nvs_close(handle);
}

using ModeOption = MS::Structs::ModeOptionStruct::Type;
static ModeOption s_period_options[kPeriodCount];

class PeriodModesManager : public MS::SupportedModesManager {
public:
    ModeOptionsProvider getModeOptionsProvider(chip::EndpointId endpoint) const override
    {
        if (endpoint != s_period_endpoint_id) {
            return ModeOptionsProvider();
        }
        return ModeOptionsProvider(s_period_options, s_period_options + kPeriodCount);
    }

    chip::Protocols::InteractionModel::Status getModeOptionByMode(chip::EndpointId endpoint, uint8_t mode,
                                                                  const ModeOption **option) const override
    {
        if (endpoint != s_period_endpoint_id || mode >= kPeriodCount) {
            return chip::Protocols::InteractionModel::Status::InvalidCommand;
        }
        *option = &s_period_options[mode];
        return chip::Protocols::InteractionModel::Status::Success;
    }
};

static PeriodModesManager s_modes_manager;

// ------------------------------------------------------------------ probes

#define DRIVE_GPIO ((gpio_num_t)CONFIG_WATER_DRIVE_GPIO)

// Level 1 (lowest) to level 8.
static const gpio_num_t kSenseGpios[] = {GPIO_NUM_24, GPIO_NUM_23, GPIO_NUM_0,  GPIO_NUM_4,
                                         GPIO_NUM_5,  GPIO_NUM_14, GPIO_NUM_12, GPIO_NUM_10};
constexpr uint8_t kLevels = sizeof(kSenseGpios) / sizeof(kSenseGpios[0]);

// Time for a sense pin to charge through poorly conducting water: ~150 kOhm into
// ~100 pF of pin and cable is ~15 us, so this leaves plenty of margin.
constexpr uint32_t kSettleUs = 200;
constexpr int kReadings = 3;
constexpr int kReadingGapMs = 5;
constexpr int kConfirmDelayMs = 3000;
constexpr int kConfirmAttempts = 3;

static uint16_t s_level_endpoint_id;

static esp_err_t init_probes()
{
#if !CONFIG_WATER_SIMULATE_LEVEL
    // Also takes GPIO23/24 back from UART0, which the boot ROM leaves connected.
    uint64_t sense_mask = 0;
    for (gpio_num_t pin : kSenseGpios) {
        sense_mask |= 1ULL << pin;
    }
    gpio_config_t sense = {};
    sense.pin_bit_mask = sense_mask;
    sense.mode = GPIO_MODE_INPUT;
    sense.pull_up_en = GPIO_PULLUP_DISABLE; // the external 470k sets the threshold
    sense.pull_down_en = GPIO_PULLDOWN_DISABLE;
    sense.intr_type = GPIO_INTR_DISABLE;
    esp_err_t err = gpio_config(&sense);
    if (err != ESP_OK) {
        return err;
    }

    gpio_config_t drive = {};
    drive.pin_bit_mask = 1ULL << DRIVE_GPIO;
    drive.mode = GPIO_MODE_OUTPUT;
    drive.pull_up_en = GPIO_PULLUP_DISABLE;
    drive.pull_down_en = GPIO_PULLDOWN_DISABLE;
    drive.intr_type = GPIO_INTR_DISABLE;
    gpio_set_level(DRIVE_GPIO, 0);
    return gpio_config(&drive);
#else
    ESP_LOGW(TAG, "SIMULATED water level, probes are ignored");
    return ESP_OK;
#endif
}

#if CONFIG_WATER_SIMULATE_LEVEL
static uint8_t s_simulated_level;

static void step_simulation()
{
    static int direction = 1;
    if (s_simulated_level == kLevels) {
        direction = -1;
    } else if (s_simulated_level == 0) {
        direction = 1;
    }
    s_simulated_level += direction;
}
#endif

// Bit n set = probe n+1 wet. False if the readings disagree (moving water).
static bool read_probes(uint8_t *wet)
{
#if CONFIG_WATER_SIMULATE_LEVEL
    *wet = (uint8_t)((1u << s_simulated_level) - 1);
    return true;
#else
    for (int i = 0; i < kReadings; i++) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(kReadingGapMs));
        }
        // No polarity reversal: the 470k limits the current to ~7 uA here, but
        // nothing would limit it the other way, so reversing adds wear.
        uint8_t reading = 0;
        gpio_set_level(DRIVE_GPIO, 1);
        esp_rom_delay_us(kSettleUs);
        for (uint8_t n = 0; n < kLevels; n++) {
            reading |= gpio_get_level(kSenseGpios[n]) << n;
        }
        gpio_set_level(DRIVE_GPIO, 0);

        if (i > 0 && reading != *wet) {
            return false;
        }
        *wet = reading;
    }
    return true;
#endif
}

// L1: consecutive wet probes from the bottom.
static uint8_t level_from_probes(uint8_t wet)
{
    uint8_t level = 0;
    while (level < kLevels && (wet & (1u << level))) {
        level++;
    }
    return level;
}

static void check_probe_fault(uint8_t wet)
{
    static uint8_t last_fault;
    uint8_t expected = (uint8_t)((1u << level_from_probes(wet)) - 1);
    uint8_t fault = wet == expected ? 0 : wet;
    if (fault != last_fault) {
        if (fault) {
            ESP_LOGW(TAG, "Probe fault: wet probe above a dry one (mask 0x%02x)", wet);
        } else {
            ESP_LOGI(TAG, "Probe fault cleared");
        }
        last_fault = fault;
    }
}

// MeasuredValue is in 0.01 %.
static uint16_t level_to_centipercent(uint8_t level)
{
    return (uint16_t)(level * 10000u / kLevels);
}

static void report_level(uint8_t level)
{
    ESP_LOGI(TAG, "Level %u/%u", level, kLevels);
    uint16_t value = level_to_centipercent(level);
    CHIP_ERROR err = chip::DeviceLayer::SystemLayer().ScheduleLambda([value]() {
        esp_matter_attr_val_t val = esp_matter_nullable_uint16(nullable<uint16_t>(value));
        if (attribute::update(s_level_endpoint_id, RelativeHumidityMeasurement::Id,
                              RelativeHumidityMeasurement::Attributes::MeasuredValue::Id, &val) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to report the level");
        }
    });
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to schedule the level report");
    }
}

// L4: a change counts only if it is still there kConfirmDelayMs later.
static uint8_t confirm_level(uint8_t reported)
{
    int candidate = -1;
    for (int i = 0; i <= kConfirmAttempts; i++) {
        uint8_t wet;
        int level = -1;
        if (read_probes(&wet)) {
            check_probe_fault(wet);
            level = level_from_probes(wet);
        }
        if (level == reported || (level >= 0 && level == candidate)) {
            return (uint8_t)level;
        }
        candidate = level;
        if (i < kConfirmAttempts) {
            vTaskDelay(pdMS_TO_TICKS(kConfirmDelayMs));
        }
    }
    return reported; // still moving; try again next period
}

// ----------------------------------------------------------------- battery

#define BATTERY_ADC_ATTEN ADC_ATTEN_DB_12
constexpr int kBatterySamples = 16;
constexpr int kBatteryDividerRatio = 2;
constexpr int64_t kBatteryPeriodUs = 3600LL * 1000000LL;
// No Li-ion cell runs the board below this, so the divider is not connected.
constexpr uint32_t kBatteryAbsentMv = 2500;
constexpr uint8_t kBatteryWarningPercent = 20;
constexpr uint8_t kBatteryCriticalPercent = 10;

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_adc_cali;
static adc_channel_t s_adc_channel;
static volatile bool s_battery_low;

static esp_err_t init_battery()
{
    adc_unit_t unit;
    esp_err_t err = adc_oneshot_io_to_channel(CONFIG_WATER_BATTERY_ADC_GPIO, &unit, &s_adc_channel);
    if (err != ESP_OK) {
        return err;
    }
    adc_oneshot_unit_init_cfg_t unit_cfg = {};
    unit_cfg.unit_id = unit;
    err = adc_oneshot_new_unit(&unit_cfg, &s_adc);
    if (err != ESP_OK) {
        return err;
    }
    adc_oneshot_chan_cfg_t chan_cfg = {};
    chan_cfg.atten = BATTERY_ADC_ATTEN;
    chan_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    err = adc_oneshot_config_channel(s_adc, s_adc_channel, &chan_cfg);
    if (err != ESP_OK) {
        return err;
    }
    adc_cali_curve_fitting_config_t cali_cfg = {};
    cali_cfg.unit_id = unit;
    cali_cfg.chan = s_adc_channel;
    cali_cfg.atten = BATTERY_ADC_ATTEN;
    cali_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    return adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_adc_cali);
}

static bool read_battery_mv(uint32_t *battery_mv)
{
    int sum = 0;
    for (int i = 0; i < kBatterySamples; i++) {
        int mv;
        if (adc_oneshot_get_calibrated_result(s_adc, s_adc_cali, s_adc_channel, &mv) != ESP_OK) {
            return false;
        }
        sum += mv;
    }
    *battery_mv = (uint32_t)(sum * kBatteryDividerRatio / kBatterySamples);
    return true;
}

// Single-cell Li-ion discharge curve; the voltage is far from linear in charge.
static uint8_t battery_percent(uint32_t mv)
{
    static const struct {
        uint16_t mv;
        uint8_t percent;
    } curve[] = {{4200, 100}, {4110, 90}, {4020, 80}, {3950, 70}, {3870, 60}, {3840, 50},
                 {3800, 40},  {3770, 30}, {3730, 20}, {3690, 10}, {3610, 5},  {3270, 0}};
    constexpr size_t n = sizeof(curve) / sizeof(curve[0]);

    if (mv >= curve[0].mv) {
        return 100;
    }
    for (size_t i = 1; i < n; i++) {
        if (mv >= curve[i].mv) {
            return (uint8_t)(curve[i].percent + (mv - curve[i].mv) * (curve[i - 1].percent - curve[i].percent) /
                                                    (curve[i - 1].mv - curve[i].mv));
        }
    }
    return 0;
}

static void report_battery()
{
    uint32_t mv;
    if (!read_battery_mv(&mv)) {
        ESP_LOGE(TAG, "Battery reading failed");
        return;
    }
    bool present = mv >= kBatteryAbsentMv;
    uint8_t percent = present ? battery_percent(mv) : 0;
    s_battery_low = present && percent <= kBatteryWarningPercent;
    ESP_LOGI(TAG, "Battery %" PRIu32 " mV, %u %%%s", mv, percent, present ? "" : " (not connected)");

    CHIP_ERROR err = chip::DeviceLayer::SystemLayer().ScheduleLambda([mv, percent, present]() {
        using namespace PowerSource;
        // Sent even with no battery: Home Assistant creates no entity for a null value.
        nullable<uint32_t> voltage(mv);
        nullable<uint8_t> half_percent; // unit is 0.5 %
        BatChargeLevelEnum charge = BatChargeLevelEnum::kOk;
        if (present) {
            half_percent = (uint8_t)(percent * 2);
            charge = percent <= kBatteryCriticalPercent  ? BatChargeLevelEnum::kCritical
                     : percent <= kBatteryWarningPercent ? BatChargeLevelEnum::kWarning
                                                         : BatChargeLevelEnum::kOk;
        }
        esp_matter_attr_val_t val = esp_matter_nullable_uint32(voltage);
        esp_err_t e1 = attribute::update(0, Id, Attributes::BatVoltage::Id, &val);
        val = esp_matter_nullable_uint8(half_percent);
        esp_err_t e2 = attribute::update(0, Id, Attributes::BatPercentRemaining::Id, &val);
        val = esp_matter_enum8(chip::to_underlying(charge));
        esp_err_t e3 = attribute::update(0, Id, Attributes::BatChargeLevel::Id, &val);
        if (e1 != ESP_OK || e2 != ESP_OK || e3 != ESP_OK) {
            ESP_LOGE(TAG, "Failed to report the battery");
        }
    });
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to schedule the battery report");
    }
}

// Woken early by a notification when the sampling period changes.
static void sensor_task(void *arg)
{
    uint8_t reported = (uint8_t)(uintptr_t)arg;
    int64_t last_battery = esp_timer_get_time();
    report_battery();

    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kPeriodSecs[s_period_mode] * 1000));
#if CONFIG_WATER_SIMULATE_LEVEL
        step_simulation();
#endif
        uint8_t level = confirm_level(reported);
        if (level != reported) {
            reported = level;
            report_level(level);
        }
        if (esp_timer_get_time() - last_battery >= kBatteryPeriodUs) {
            last_battery = esp_timer_get_time();
            report_battery();
        }
    }
}

// -------------------------------------------------------- firmware updates

// U5: refuse a download on a low battery. The daily query offers it again.
class BatteryAwareOTADriver : public chip::DeviceLayer::ExtendedOTARequestorDriver {
public:
    void UpdateAvailable(const chip::UpdateDescription &update, chip::System::Clock::Seconds32 delay) override
    {
        if (!s_battery_low) {
            ExtendedOTARequestorDriver::UpdateAvailable(update, delay);
            return;
        }
        ESP_LOGW(TAG, "Battery low, not updating to version %" PRIu32, update.softwareVersion);
        // Deferred: the requestor is still handling the query response here.
        chip::DeviceLayer::SystemLayer().ScheduleLambda([this]() { mRequestor->CancelImageUpdate(); });
    }
};

static BatteryAwareOTADriver s_ota_driver;

// U4: after an update the bootloader returns to the old firmware on the next reset
// unless this one is confirmed. Confirm once Thread attaches (or if the device was
// never paired); give up after kConfirmTimeoutUs. Any crash before then also
// rolls back.
constexpr uint64_t kConfirmTimeoutUs = 30ULL * 60 * 1000000;
static esp_timer_handle_t s_confirm_timer;

static void start_update_check()
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) != ESP_OK ||
        state != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    ESP_LOGI(TAG, "First run after an update, waiting for Thread to confirm it");
    esp_timer_create_args_t args = {};
    args.callback = [](void *) {
        ESP_LOGE(TAG, "New firmware did not join Thread, rolling back");
        esp_ota_mark_app_invalid_rollback_and_reboot();
    };
    args.name = "ota_confirm";
    ESP_ERROR_CHECK(esp_timer_create(&args, &s_confirm_timer));
    ESP_ERROR_CHECK(esp_timer_start_once(s_confirm_timer, kConfirmTimeoutUs));
}

// Matter thread only.
static void confirm_update()
{
    if (!s_confirm_timer) {
        return;
    }
    esp_timer_stop(s_confirm_timer);
    esp_timer_delete(s_confirm_timer);
    s_confirm_timer = nullptr;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(TAG, "New firmware confirmed: %s", esp_err_to_name(err));
}

// ----------------------------------------------------------- factory reset

#define BUTTON_GPIO GPIO_NUM_9 // BOOT button, active low
constexpr int64_t kResetHoldUs = 10LL * 1000000LL;
static TaskHandle_t s_button_task;

// gpio_wakeup_enable() turns the pin's interrupt into a level one, which would fire
// continuously while the button is held. Mask it here; button_task re-enables it.
static void IRAM_ATTR button_isr(void *)
{
    gpio_ll_intr_disable(&GPIO, BUTTON_GPIO);
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_button_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void button_task(void *)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        int64_t pressed_at = esp_timer_get_time();
        bool reset = false;
        while (gpio_get_level(BUTTON_GPIO) == 0) {
            if (!reset && esp_timer_get_time() - pressed_at >= kResetHoldUs) {
                reset = true;
                ESP_LOGW(TAG, "Factory reset");
                esp_matter::factory_reset(); // restarts the device
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        gpio_intr_enable(BUTTON_GPIO);
    }
}

static esp_err_t init_button()
{
    if (xTaskCreate(button_task, "button", 4096, NULL, 5, &s_button_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << BUTTON_GPIO;
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_LOW_LEVEL;

    esp_err_t err = gpio_install_isr_service(0);
    if (err == ESP_OK) {
        err = gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL);
    }
    if (err == ESP_OK) {
        err = gpio_config(&cfg);
    }
    if (err == ESP_OK) {
        err = gpio_wakeup_enable(BUTTON_GPIO, GPIO_INTR_LOW_LEVEL);
    }
    if (err == ESP_OK) {
        err = esp_sleep_enable_gpio_wakeup();
    }
    return err;
}

// ------------------------------------------------------------------ Matter

static void open_commissioning_window_if_necessary()
{
    if (chip::Server::GetInstance().GetFabricTable().FabricCount() != 0) {
        return;
    }
    auto &manager = chip::Server::GetInstance().GetCommissioningWindowManager();
    if (manager.IsCommissioningWindowOpen()) {
        return;
    }
    // BLE memory is released after pairing, so only DNS-SD is possible until restart.
    CHIP_ERROR err = manager.OpenBasicCommissioningWindow(chip::System::Clock::Seconds16(300),
                                                          chip::CommissioningWindowAdvertisement::kDnssdOnly);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to open commissioning window: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::kThreadConnectivityChange:
        if (event->ThreadConnectivityChange.Result == chip::DeviceLayer::kConnectivity_Established) {
            confirm_update();
        }
        break;
    case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
        ESP_LOGI(TAG, "Commissioning complete");
        break;
    case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
        open_commissioning_window_if_necessary();
        break;
    default:
        break;
    }
}

static esp_err_t identify_cb(identification::callback_type_t type, uint16_t endpoint_id, uint8_t effect_id,
                             uint8_t effect_variant, void *priv_data)
{
    ESP_LOGI(TAG, "Identify: type %u", type);
    return ESP_OK;
}

static esp_err_t attribute_cb(attribute::callback_type_t type, uint16_t endpoint_id, uint32_t cluster_id,
                              uint32_t attribute_id, esp_matter_attr_val_t *val, void *priv_data)
{
    if (endpoint_id != s_period_endpoint_id || cluster_id != ModeSelect::Id ||
        attribute_id != ModeSelect::Attributes::CurrentMode::Id) {
        return ESP_OK;
    }
    uint8_t mode = val->val.u8;
    if (type == attribute::PRE_UPDATE && mode >= kPeriodCount) {
        return ESP_ERR_INVALID_ARG;
    }
    if (type == attribute::POST_UPDATE && mode != s_period_mode) {
        s_period_mode = mode;
        save_period(kPeriodSecs[mode]);
        ESP_LOGI(TAG, "Sampling period set to %s", kPeriodLabels[mode]);
        if (s_sensor_task) {
            xTaskNotifyGive(s_sensor_task);
        }
    }
    return ESP_OK;
}

static void create_endpoints(uint8_t initial_level)
{
    node::config_t node_config;
    node_t *node = node::create(&node_config, attribute_cb, identify_cb);
    ABORT_APP_ON_FAILURE(node != nullptr, ESP_LOGE(TAG, "Failed to create node"));

    // Matter has no widely supported tank level type, hence humidity (M2). The real
    // level is set up front because Home Assistant may skip an entity that is null.
    endpoint::humidity_sensor::config_t level_config;
    level_config.relative_humidity_measurement.measured_value = level_to_centipercent(initial_level);
    level_config.relative_humidity_measurement.min_measured_value = (uint16_t)0;
    level_config.relative_humidity_measurement.max_measured_value = (uint16_t)10000;
    endpoint_t *level_ep = endpoint::humidity_sensor::create(node, &level_config, ENDPOINT_FLAG_NONE, NULL);
    ABORT_APP_ON_FAILURE(level_ep != nullptr, ESP_LOGE(TAG, "Failed to create level endpoint"));
    s_level_endpoint_id = endpoint::get_id(level_ep);

    for (uint8_t i = 0; i < kPeriodCount; i++) {
        s_period_options[i].label = chip::CharSpan::fromCharString(kPeriodLabels[i]);
        s_period_options[i].mode = i;
    }
    endpoint::mode_select::config_t period_config;
    strncpy(period_config.mode_select.description, "Sampling period",
            sizeof(period_config.mode_select.description) - 1);
    period_config.mode_select.current_mode = s_period_mode;
    period_config.mode_select.delegate = static_cast<MS::SupportedModesManager *>(&s_modes_manager);
    endpoint_t *period_ep = endpoint::mode_select::create(node, &period_config, ENDPOINT_FLAG_NONE, NULL);
    ABORT_APP_ON_FAILURE(period_ep != nullptr, ESP_LOGE(TAG, "Failed to create sampling period endpoint"));
    s_period_endpoint_id = endpoint::get_id(period_ep);

    endpoint_t *root_ep = endpoint::get(node, 0);
    endpoint::power_source::config_t power_config;
    power_config.power_source.feature_flags = ps_cluster::feature::battery::get_id();
    esp_err_t err = endpoint::power_source::add(root_ep, &power_config);
    ABORT_APP_ON_FAILURE(err == ESP_OK, ESP_LOGE(TAG, "Failed to add power source"));
    cluster_t *power = cluster::get(root_ep, PowerSource::Id);
    ps_cluster::attribute::create_bat_voltage(power, nullable<uint32_t>(0), nullable<uint32_t>(0),
                                              nullable<uint32_t>(4294967294));
    ps_cluster::attribute::create_bat_percent_remaining(power, nullable<uint8_t>(0), nullable<uint8_t>(0),
                                                        nullable<uint8_t>(200));
}

extern "C" void app_main()
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(err));
    }

    esp_pm_config_t pm_config = {};
    pm_config.max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm_config.min_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    pm_config.light_sleep_enable = true;
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));

    start_update_check();
    load_period();
    ESP_ERROR_CHECK(init_probes());
    ESP_ERROR_CHECK(init_battery());
    ESP_ERROR_CHECK(init_button());

    // The first reading is taken as is; ripples are sorted out on the next sample.
    uint8_t wet = 0;
    read_probes(&wet);
    check_probe_fault(wet);
    uint8_t level = level_from_probes(wet);
    ESP_LOGI(TAG, "Level %u/%u at boot, sampling every %s", level, kLevels, kPeriodLabels[s_period_mode]);

    create_endpoints(level);

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
    esp_openthread_platform_config_t thread_config = {
        .radio_config = ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG(),
        .host_config = ESP_OPENTHREAD_DEFAULT_HOST_CONFIG(),
        .port_config = ESP_OPENTHREAD_DEFAULT_PORT_CONFIG(),
    };
    set_openthread_platform_config(&thread_config);
#endif

    // Before start(), which launches the requestor from an event; it only stores
    // pointers, so it does not need the stack to be running.
    static esp_matter_ota_requestor_impl_t ota_impl;
    ota_impl.driver = &s_ota_driver;
    esp_matter_ota_config_t ota_config = {};
    ota_config.impl = &ota_impl;
    ESP_ERROR_CHECK(esp_matter_ota_requestor_set_config(ota_config));

    err = esp_matter::start(app_event_cb);
    ABORT_APP_ON_FAILURE(err == ESP_OK, ESP_LOGE(TAG, "Failed to start Matter: %d", err));

    chip::DeviceLayer::SystemLayer().ScheduleLambda([]() {
        if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0) {
            confirm_update(); // not paired, so there is no Thread network to join
        }
    });

    BaseType_t created = xTaskCreate(sensor_task, "sensor", 4096, (void *)(uintptr_t)level, 5, &s_sensor_task);
    ABORT_APP_ON_FAILURE(created == pdPASS, ESP_LOGE(TAG, "Failed to create sensor task"));

    PrintOnboardingCodes(chip::RendezvousInformationFlags(chip::RendezvousInformationFlag::kBLE));
}

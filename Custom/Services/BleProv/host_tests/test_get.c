/*
 * config.get of ble_prov_config.c: it reads back what config.set stored and
 * never gives out a secret.
 */
#include <string.h>

#include "config_test_util.h"
#include "ct_prov_vectors.h"
#include "fake_backend.h"
#include "harness.h"

#if BLE_PROV_TEST_ALL_INTERFACES
static void reads_back_what_was_set(void)
{
    const char *ctx = "config.get";
    config_call_t set = set_call(PAYLOAD_ALL_SECTIONS, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    expect_ok(&get, ctx);
    expect_data(&get,
                "{\"wifi\":{\"ssid\":\"Office\",\"bssid\":\"AA:BB:CC:DD:EE:FF\"},"
                "\"cellular\":{\"apn\":\"cmiot.iot\",\"username\":\"device\",\"auth\":\"chap\",\"roaming\":true},"
                "\"halow\":{\"ssid\":\"CT-HaLow\",\"country\":\"CN\"},"
                "\"ethernet\":{\"ip_mode\":\"static\",\"ip\":\"192.168.60.232\",\"gateway\":\"192.168.60.1\","
                "\"netmask\":\"255.255.255.0\"},"
                "\"comm\":{\"type\":\"wifi\"},"
                "\"mqtt\":{\"enable\":true,\"host\":\"mqtt.example.com\",\"port\":8883,\"client_id\":\"NE301-1\","
                "\"username\":\"device\",\"tls\":false,\"topic\":\"ct/NE301/data\",\"qos\":1},"
                "\"webhook\":{\"enable\":true,\"url\":\"https://ops.example.com/hooks/camera\"}}",
                ctx);
    call_free(&set);
    call_free(&get);
}
#endif

static bool holds_key(const cJSON *item, const char *key)
{
    const cJSON *child = NULL;

    if (item->string != NULL && strcmp(item->string, key) == 0) {
        return true;
    }
    cJSON_ArrayForEach(child, item) {
        if (holds_key(child, key)) {
            return true;
        }
    }
    return false;
}

static void leaves_secrets_out(void)
{
    const char *ctx = "config.get secrets";
    static const char *const secrets[] = {"password", "pin", "secret"};
#if BLE_PROV_TEST_ALL_INTERFACES
    const char *payload = PAYLOAD_ALL_SECTIONS;
#else
    const char *payload =
        "{\"wifi\":" PAYLOAD_WIFI_ALL ",\"mqtt\":" PAYLOAD_MQTT_ALL ",\"webhook\":" PAYLOAD_WEBHOOK_ALL "}";
#endif
    config_call_t set = set_call(payload, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    call_free(&set);
    for (size_t i = 0; i < sizeof(secrets) / sizeof(secrets[0]); i++) {
        CHECK(!holds_key(get.data, secrets[i]), ctx, "the answer holds a '%s' key", secrets[i]);
    }
    char *text = harness_json_print(get.data, ctx);

    CHECK(text != NULL && strstr(text, "secret12") == NULL && strstr(text, "pw123456") == NULL &&
              strstr(text, "whsec_x") == NULL,
          ctx, "no stored secret value appears in the answer");
    cJSON_free(text);
    call_free(&get);
}

static void describes_an_unconfigured_device(void)
{
    const char *ctx = "config.get unconfigured";
    config_call_t get = get_call();

    expect_ok(&get, ctx);
    expect_data(&get,
                "{\"mqtt\":{\"enable\":false,\"host\":\"\",\"port\":1883,\"tls\":false,\"qos\":0},"
                "\"webhook\":{\"enable\":false}}",
                ctx);
    call_free(&get);
}

static void mqtt_enable_follows_the_upload_protocol(void)
{
    const char *ctx = "config.get mqtt.enable";
    const char *mqtt_on = "{\"mqtt\":{\"enable\":true,\"host\":\"h\",\"port\":1883}}";
    const char *mqtt_off = "{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883}}";
    const char *webhook_on = "{\"webhook\":{\"enable\":true,\"url\":\"https://ops.example.com/hooks/camera\"}}";

    config_call_t set = set_call(mqtt_on, ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    CHECK(cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")), ctx, "mqtt enabled");
    call_free(&set);
    call_free(&get);

    set = set_call(webhook_on, ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(!cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")) &&
              cJSON_IsTrue(item_of(item_of(get.data, "webhook"), "enable")),
          ctx, "the captures go to the webhook");
    call_free(&set);
    call_free(&get);

    set = set_call(mqtt_off, ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(!cJSON_IsTrue(item_of(item_of(get.data, "mqtt"), "enable")), ctx, "mqtt stays off");
    call_free(&set);
    call_free(&get);
}

static void omits_the_automatic_client_id(void)
{
    const char *ctx = "config.get mqtt.client_id";

    config_call_t set = set_call("{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883}}", ctx);
    config_call_t get = get_call();

    expect_ok(&set, ctx);
    CHECK(item_of(item_of(get.data, "mqtt"), "client_id") == NULL, ctx, "no client_id was given");
    call_free(&set);
    call_free(&get);

    set = set_call("{\"mqtt\":{\"enable\":false,\"host\":\"h\",\"port\":1883,\"client_id\":\"cam-01\"}}", ctx);
    get = get_call();
    expect_ok(&set, ctx);
    CHECK(strcmp(item_of(item_of(get.data, "mqtt"), "client_id")->valuestring, "cam-01") == 0, ctx, "client_id read back");
    call_free(&set);
    call_free(&get);
}

static void wifi_is_the_most_recently_used_network(void)
{
    const char *ctx = "config.get wifi";
    static const char *const order[] = {
        "{\"wifi\":{\"ssid\":\"A\"}}", "{\"wifi\":{\"ssid\":\"B\"}}", "{\"wifi\":{\"ssid\":\"A\"}}",
    };
    static const char *const expected[] = {"A", "B", "A"};

    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        config_call_t set = set_call(order[i], ctx);
        config_call_t get = get_call();

        expect_ok(&set, ctx);
        CHECK(strcmp(item_of(item_of(get.data, "wifi"), "ssid")->valuestring, expected[i]) == 0, ctx, "network %s",
              expected[i]);
        call_free(&set);
        call_free(&get);
    }
}

static void survives_read_failures(void)
{
    const char *ctx = "config.get read failures";

    fake.network_read_result = AICAM_ERROR_NOT_INITIALIZED;
    config_call_t get = get_call();

    expect_ok(&get, ctx);
    CHECK(item_of(get.data, "wifi") == NULL && item_of(get.data, "cellular") == NULL && item_of(get.data, "comm") == NULL,
          ctx, "no network section can be read");
    call_free(&get);

    fake_reset();
    fake.alloc_fail_at = 1;    // the first block of the read-back does not come
    get = get_call();
    expect_error(&get, CTPROV_ERR_INTERNAL_ERROR, ctx);
    call_free(&get);
}

#if NETIF_ETH_WAN_IS_ENABLE
static void factory_reset_forgets_the_ethernet_settings(void)
{
    // The Ethernet settings live in a record of their own, outside the JSON
    // configuration the factory reset restores: they have to go with it.
    const char *ctx = "factory reset";
    config_call_t set = set_call("{\"wifi\":{\"ssid\":\"Office\"},\"ethernet\":" PAYLOAD_ETH_STATIC "}", ctx);

    expect_ok(&set, ctx);
    call_free(&set);

    ble_prov_config_reset_persisted();

    config_call_t get = get_call();

    expect_ok(&get, ctx);
    CHECK(item_of(get.data, "ethernet") == NULL, ctx, "ethernet is back to its compiled-in default, got %s",
          (item_of(get.data, "ethernet") != NULL) ? harness_json_print(item_of(get.data, "ethernet"), ctx) : "");
    call_free(&get);

    uint32_t before = calls_total();

    ble_prov_config_eth_boot_apply();
    CHECK(calls_total() == before, ctx, "nothing is restored at the next boot");

    // what the JSON configuration holds is the caller's business
    config_call_t wifi = get_call();

    CHECK(strcmp(item_of(item_of(wifi.data, "wifi"), "ssid")->valuestring, "Office") == 0, ctx,
          "the Wi-Fi settings are not this call's to touch");
    call_free(&wifi);
}
#endif

static void agrees_with_the_golden_shape(void)
{
    const char *ctx = "env-resp-config-get";
    cJSON *vector = harness_json_parse(k_env_resp_config_get.json_text, ctx);
    config_call_t get = get_call();
    const cJSON *item = NULL;
    cJSON *documented_wifi = item_of(item_of(vector, "data"), "wifi");

    // a mapping "section name -> stored value". The documented example masks
    // the Wi-Fi password; this firmware leaves the passwords out instead.
    cJSON_ArrayForEach(item, item_of(vector, "data")) {
        CHECK(cJSON_IsObject(item), ctx, "%s is an object", item->string);
    }
    CHECK(cJSON_IsObject(get.data), ctx, "the answer is a mapping");
    CHECK(cJSON_IsString(item_of(documented_wifi, "password")) &&
              strchr(item_of(documented_wifi, "password")->valuestring, '*') != NULL,
          ctx, "the documented example masks the password");
    call_free(&get);
    cJSON_Delete(vector);
}

void test_get(void)
{
    fake_reset();
#if BLE_PROV_TEST_ALL_INTERFACES
    reads_back_what_was_set();
#endif
    fake_reset();
    leaves_secrets_out();
    fake_reset();
    describes_an_unconfigured_device();
    fake_reset();
    mqtt_enable_follows_the_upload_protocol();
    fake_reset();
    omits_the_automatic_client_id();
    fake_reset();
    wifi_is_the_most_recently_used_network();
    fake_reset();
    survives_read_failures();
    fake_reset();
#if NETIF_ETH_WAN_IS_ENABLE
    factory_reset_forgets_the_ethernet_settings();
#endif
    fake_reset();
    agrees_with_the_golden_shape();
}

// Host test for firmware/main/ota_policy.h (make ota-test).
#include "ota_policy.h"
#include <assert.h>
#include <stdio.h>

static void test_versions(void) {
    assert(ota_version_valid("v1.0.1", 6));
    assert(ota_version_valid("1.2.3-rc.1+build", 16));
    assert(!ota_version_valid("", 0));
    assert(!ota_version_valid("../x", 4));
    assert(!ota_version_valid("v1/0", 4));
    assert(!ota_version_valid("v1?a", 4));
    assert(!ota_version_valid("v1 0", 4));
    assert(!ota_version_valid("..", 2));
    char big[OTA_VERSION_MAX + 2];
    memset(big, '1', sizeof(big));
    assert(ota_version_valid(big, OTA_VERSION_MAX));
    assert(!ota_version_valid(big, OTA_VERSION_MAX + 1));

    assert(ota_version_compare("v1.0.0", "v1.0.0") == 0);
    assert(ota_version_compare("v1.0.1", "v1.0.0") == 1);
    assert(ota_version_compare("1.0.1", "v1.0.0") == 1);
    assert(ota_version_compare("v1.0.0", "v1.0.1") == -1);
    assert(ota_version_compare("v0.9.9", "v1.0.0") == -1);
    assert(ota_version_compare("v1.10.0", "v1.9.0") == 1);
    assert(ota_version_compare("v1.0.0-rc.2", "v1.0.0-rc.1") == 1);
    assert(ota_version_compare("garbage", "v1.0.0") == 1);
}

static void test_header(void) {
    char header[64], dev[32];
    assert(iotcloud_header_from_topic("v1/loc123/dev456/speaker/aux/announce", header, sizeof(header), dev, sizeof(dev)));
    assert(strcmp(header, "v1/loc123/dev456/") == 0);
    assert(strcmp(dev, "dev456") == 0);
    assert(!iotcloud_header_from_topic("v2/loc/dev/s/aux/announce", header, sizeof(header), dev, sizeof(dev)));
    assert(!iotcloud_header_from_topic("v1//dev/s", header, sizeof(header), dev, sizeof(dev)));
    assert(!iotcloud_header_from_topic("v1/loc//s", header, sizeof(header), dev, sizeof(dev)));
    assert(!iotcloud_header_from_topic("v1/loc/dev", header, sizeof(header), dev, sizeof(dev)));
    assert(!iotcloud_header_from_topic("v1/loc/dev/s", header, 8, dev, sizeof(dev)));
    assert(!iotcloud_header_from_topic("v1/loc/device/s", header, sizeof(header), dev, 4));
}

static void test_status_json(void) {
    char out[256];
    assert(ota_status_json(out, sizeof(out), 200, "New image confirmed", "v1.0.1"));
    assert(strcmp(out, "{\"code\":200,\"message\":\"New image confirmed\",\"requestedVersion\":\"v1.0.1\"}") == 0);
    assert(ota_status_json(out, sizeof(out), 400, "bad \"quote\" \\ and\nnewline", NULL));
    assert(strcmp(out, "{\"code\":400,\"message\":\"bad \\\"quote\\\" \\\\ and newline\"}") == 0);
    assert(!ota_status_json(out, 20, 200, "too long for the buffer", "v1.0.1"));
}

static void test_reboot_reason(void) {
    assert(strcmp(iotcloud_reboot_reason(1), "Power On") == 0);
    assert(strcmp(iotcloud_reboot_reason(4), "Exception/Panic") == 0);
    assert(strcmp(iotcloud_reboot_reason(11), "USB Reset") == 0);
    assert(strcmp(iotcloud_reboot_reason(42), "Unknown") == 0);
}

int main(void) {
    test_versions();
    test_header();
    test_status_json();
    test_reboot_reason();
    puts("ota policy: versions, topic header, status JSON and reboot reasons OK");
    return 0;
}

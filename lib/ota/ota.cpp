#include "ota.h"

#include <HTTPClient.h>
#include <Update.h>
#include <WiFiClientSecure.h>

#include "certs/amazon_root_ca1.h"
#include "growcast_api.h"

bool Ota::performUpdate(uint32_t version) {
    String url = GrowcastApi::firmwareUrl(version);
    log_i("[OTA:START] version=%u", version);

    WiFiClientSecure tls;
    WiFiClient plain;
    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(30000);

    bool began;
    if (url.startsWith("https://")) {
        tls.setCACert(AMAZON_ROOT_CA1);
        began = http.begin(tls, url);
    } else {
        began = http.begin(plain, url);
    }
    if (!began) return false;

    const char *headers[] = {"Content-Version"};
    http.collectHeaders(headers, 1);

    int code = http.GET();
    if (code != 200) {
        log_e("[OTA:HTTP_FAIL] %d", code);
        http.end();
        return false;
    }
    int contentLength = http.getSize();
    log_i("[OTA:DOWNLOAD] len=%d server-version=%s", contentLength,
          http.header("Content-Version").c_str());
    if (contentLength <= 0) {
        http.end();
        return false;
    }

    if (!Update.begin(contentLength)) {
        log_e("[OTA:BEGIN_FAIL] %s", Update.errorString());
        http.end();
        return false;
    }

    size_t written = Update.writeStream(http.getStream());
    http.end();

    if (written != static_cast<size_t>(contentLength)) {
        log_e("[OTA:SHORT_WRITE] %u/%d", written, contentLength);
        Update.abort();
        return false;
    }
    if (!Update.end()) {
        log_e("[OTA:END_FAIL] %s", Update.errorString());
        return false;
    }
    if (!Update.isFinished()) {
        log_e("[OTA:NOT_FINISHED]");
        return false;
    }
    log_i("[OTA:OK] rebooting into new firmware");
    return true;
}

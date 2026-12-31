#include "graphics/map/URLService.h"
#include "WiFiClient.h"
#include "graphics/map/MapTileSettings.h"
#include "graphics/map/TileProvider.h"
#include "lvgl.h"
#include "util/ILog.h"
#include "util/PNGDecoder.h"

#if defined(ARDUINO_ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32P4)

#include "WiFi.h"
#include "esp_wifi.h"

#ifndef MUI_MAX_TLS_TIMEOUT
#define MUI_MAX_TLS_TIMEOUT 5000
#endif

#ifndef MUI_MAX_IDLE_SPINS
#define MUI_MAX_IDLE_SPINS 100
#endif

URLService::URLService(Callback cb) : ITileService("HTTP:"), saveCB(cb)
{
    initPNGDecoder();
}

URLService::~URLService() {}

bool URLService::load(const char *name, void *img)
{
    lv_image_dsc_t *img_dsc = loadRaw(name);
    if (!img_dsc)
        return false;
    lv_obj_t *img_obj = (lv_obj_t *)img;
    lv_image_set_src(img_obj, img_dsc);
    if (lv_image_get_src(img_obj) != img_dsc) {
        ILOG_ERROR("lv_image_set_src failed for tile %s", name);
        if (img_dsc->data && img_dsc->data_size > 0)
            lv_free((void *)img_dsc->data);
        lv_free(img_dsc);
        return false;
    }
    return true;
}

lv_image_dsc_t *URLService::loadRaw(const char *name)
{
    if (WiFi.status() != WL_CONNECTED) {
        ILOG_DEBUG("URLService::loadRaw skipped (WiFi not connected)");
        return nullptr;
    }

#ifdef MUI_WIFI_PS_MIN_MODEM
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
#elif defined(MUI_WIFI_PS_NONE)
    esp_wifi_set_ps(WIFI_PS_NONE);
#endif

    std::string url = TileProvider::url(name);
    if (url.empty()) {
        return nullptr;
    }

    size_t len = 0;
    uint8_t *pngImage = nullptr;
    // guard frees pngImage on all exit paths; never call lv_free(pngImage) explicitly
    struct LvFreeGuard {
        uint8_t *&ptr;
        ~LvFreeGuard()
        {
            if (ptr)
                lv_free(ptr);
        }
    } pngGuard{pngImage};
    http.setReuse(true);

    if (!http.begin(url.c_str())) {
        ILOG_ERROR("ERROR begin %s", url.c_str());
        return nullptr;
    }

    http.addHeader("Accept", "image/png,image/*;q=0.9,*/*;q=0.8");
    http.addHeader("Connection", "keep-alive");
    char userAgentBuf[128];
    snprintf(userAgentBuf, sizeof(userAgentBuf), "meshtastic/2.8 (ESP32; ID-%08X) contact@meshtastic.org",
             MapTileSettings::getUniqueId());

    http.setUserAgent(userAgentBuf);
    http.setTimeout(MUI_MAX_TLS_TIMEOUT);

    int httpCode = http.GET();
    if (httpCode != HTTP_CODE_OK) {
        ILOG_ERROR("ERROR GET %s : %d", url.c_str(), httpCode);
        http.end();
        return nullptr;
    }

    int contentLen = http.getSize();
    if (contentLen == 0) {
        ILOG_WARN("GET %s : empty", url.c_str());
        http.end();
        return nullptr;
    }

    WiFiClient *stream = http.getStreamPtr();
    if (!stream) {
        ILOG_ERROR("no WiFiClient stream");
        http.end();
        return nullptr;
    }

    size_t bytesRead = 0;
    uint16_t idleSpins = 0;
    const uint16_t maxIdleSpins = MUI_MAX_IDLE_SPINS;

    if (contentLen > 0) {
        len = (size_t)contentLen;
        pngImage = (uint8_t *)lv_malloc(len);
        if (!pngImage) {
            ILOG_ERROR("lv_malloc failed for %s (%u bytes)", url.c_str(), (unsigned int)len);
            http.end();
            return nullptr;
        }

        while (bytesRead < len) {
            size_t available = stream->available();
            if (available == 0) {
                if (!http.connected() || ++idleSpins > maxIdleSpins) {
                    break;
                }
                delay(5);
                continue;
            }

            idleSpins = 0;
            size_t toRead = available;
            size_t remaining = len - bytesRead;
            if (toRead > remaining) {
                toRead = remaining;
            }

            int got = stream->read(pngImage + bytesRead, toRead);
            if (got <= 0) {
                break;
            }
            bytesRead += (size_t)got;
        }

        if (bytesRead != len) {
            ILOG_ERROR("http read error %s : %u != %u", url.c_str(), (unsigned int)bytesRead, (unsigned int)len);
            http.end();
            return nullptr;
        }
    } else {
        // Chunked or unknown Content-Length: grow buffer dynamically up to 128 KB
        constexpr size_t MAX_TILE_BYTES = 128U * 1024U;
        size_t cap = 8192U;
        pngImage = (uint8_t *)lv_malloc(cap);
        if (!pngImage) {
            ILOG_ERROR("lv_malloc failed for chunked %s", url.c_str());
            http.end();
            return nullptr;
        }

        while (bytesRead < MAX_TILE_BYTES) {
            size_t available = stream->available();
            if (available == 0) {
                if (!http.connected() || ++idleSpins > maxIdleSpins) {
                    break;
                }
                delay(5);
                continue;
            }

            idleSpins = 0;
            size_t needed = bytesRead + available;
            if (needed > MAX_TILE_BYTES) {
                needed = MAX_TILE_BYTES;
            }
            if (needed > cap) {
                size_t newCap = cap * 2;
                while (newCap < needed)
                    newCap *= 2;
                if (newCap > MAX_TILE_BYTES)
                    newCap = MAX_TILE_BYTES;
                uint8_t *grown = (uint8_t *)lv_realloc(pngImage, newCap);
                if (!grown) {
                    ILOG_ERROR("lv_realloc failed for %s (%u bytes)", url.c_str(), (unsigned int)newCap);
                    http.end();
                    return nullptr;
                }
                pngImage = grown;
                cap = newCap;
            }

            size_t toRead = std::min(available, cap - bytesRead);
            int got = stream->read(pngImage + bytesRead, toRead);
            if (got <= 0) {
                break;
            }
            bytesRead += (size_t)got;
        }

        if (bytesRead == 0) {
            ILOG_WARN("GET %s : empty chunked response", url.c_str());
            http.end();
            return nullptr;
        }
        len = bytesRead;
    }

    ILOG_DEBUG("SUCCESS: GET %s (%u bytes)", url.c_str(), (unsigned int)len);

    lv_image_dsc_t *img_dsc = nullptr;
    bool decoded = MapTileSettings::color() ? decodeImgColor(pngImage, len, &img_dsc) : decodeImgGrey(pngImage, len, &img_dsc);
    http.end();
    if (!decoded) {
        ILOG_ERROR("Failed to decode tile image %s", name);
        return nullptr; // pngGuard frees pngImage
    }

    if (saveCB && MapTileSettings::saveOK()) {
        bool saveResult = saveCB(name, pngImage, len);
        ILOG_DEBUG("save png to SD -> %s", saveResult ? "OK" : "failed");
    }
    // pngGuard frees pngImage; img_dsc->data (decoded pixels) is a separate allocation
    return img_dsc;
}

#endif

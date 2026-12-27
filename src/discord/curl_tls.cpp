#include "pscordia/discord/curl_tls.hpp"

#include <curl/curl.h>
#include <fstream>
#include <sys/stat.h>

namespace pscordia {

namespace {

bool isReadableNonEmptyFile(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    struct stat st {};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    return f.is_open() && f.good();
}

}  // namespace

bool configureCurlTls(void* curlHandle,
                      bool verifyTls,
                      const std::string& caPath,
                      std::string& outError,
                      bool restrictHttpsOnly) {
    if (!curlHandle) {
        outError = "TLS config failed: null CURL handle";
        return false;
    }
    auto* curl = static_cast<CURL*>(curlHandle);

    if (verifyTls) {
        if (!isReadableNonEmptyFile(caPath)) {
            outError = "TLS verification required but CA bundle is missing/unreadable: " + caPath;
            return false;
        }
        if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK) {
            outError = "curl_easy_setopt(CURLOPT_SSL_VERIFYPEER) failed";
            return false;
        }
        if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK) {
            outError = "curl_easy_setopt(CURLOPT_SSL_VERIFYHOST) failed";
            return false;
        }
        if (curl_easy_setopt(curl, CURLOPT_CAINFO, caPath.c_str()) != CURLE_OK) {
            outError = "curl_easy_setopt(CURLOPT_CAINFO) failed";
            return false;
        }
        if (restrictHttpsOnly) {
#if LIBCURL_VERSION_NUM >= 0x075500
            if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK) {
                outError = "curl_easy_setopt(CURLOPT_PROTOCOLS_STR) failed";
                return false;
            }
#else
            if (curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS) != CURLE_OK) {
                outError = "curl_easy_setopt(CURLOPT_PROTOCOLS) failed";
                return false;
            }
#endif
        }
        return true;
    }

    if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L) != CURLE_OK) {
        outError = "curl_easy_setopt(CURLOPT_SSL_VERIFYPEER=0) failed";
        return false;
    }
    if (curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L) != CURLE_OK) {
        outError = "curl_easy_setopt(CURLOPT_SSL_VERIFYHOST=0) failed";
        return false;
    }
    return true;
}

}  // namespace pscordia

#pragma once

#include <string>

namespace pscordia {

/**
 * Centralized fail-closed TLS policy for all libcurl handles (TLS-1).
 * When verifyTls is true, missing/unreadable/empty CA bundles or any failed
 * curl_easy_setopt call abort immediately and return false BEFORE perform().
 */
bool configureCurlTls(void* curlHandle,
                      bool verifyTls,
                      const std::string& caPath,
                      std::string& outError,
                      bool restrictHttpsOnly = true);

}  // namespace pscordia

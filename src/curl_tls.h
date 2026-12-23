#pragma once
#include <string>

namespace curl_tls {

// Режим, который войдёт в силу для всех новых easy-хэндлов,
// а также причина ошибки (для логирования и текста ошибки в UI).
struct Result {
    bool native_ca_active;   // системное хранилище доступно и будет использоваться
    bool ca_info_active;     // cacert.pem найден и привязан через CURLOPT_CAINFO
    std::string error;       // ненулевой — если оба способа недоступны
};

Result initialize();

bool apply(void* curl_easy_handle);

} // namespace curl_tls

#pragma once
#include <string>

namespace curl_tls {

// Режим для новых easy-хэндлов и причина ошибки
// (для логирования и текста ошибки в UI).
struct Result {
    bool native_ca_active = false; // используется хранилище Windows
    bool ca_info_active = false;   // используется cacert.pem
    std::string error;             // непустая строка, если инициализация не удалась
};

// Потокобезопасна, инициализация выполняется один раз.
Result initialize();

// curl_easy_handle имеет тип CURL*.
// false: хэндл пустой или настроить TLS не удалось.
bool apply(void* curl_easy_handle);

} // namespace curl_tls

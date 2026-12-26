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

// Путь к найденному cacert.pem в UTF-8 (пусто, если используется нативный CA).
std::string ca_bundle_path();

} // namespace curl_tls

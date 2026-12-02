#pragma once
#include <string_view>

int worker_count(std::string_view value);
int retry_limit(const char* value);

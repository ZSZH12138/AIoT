#pragma once
#include <string>
class Settings {
public:
    explicit Settings(const std::string&, bool = false) {}
    int GetInt(const std::string&, int default_value) const { return default_value; }
    void SetInt(const std::string&, int) {}
};

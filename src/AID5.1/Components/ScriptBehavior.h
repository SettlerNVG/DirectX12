#pragma once

#include <map>
#include <string>
#include <variant>

using ScriptValue = std::variant<double, bool, std::string>;

struct ScriptBehavior {
    std::string file;
    std::string className;
    std::map<std::string, ScriptValue> fields;
};

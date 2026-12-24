#pragma once

#include <map>
#include <string>
#include <variant>
#include <vector>

using ScriptValue = std::variant<double, bool, std::string>;

struct ScriptBehavior {
    std::string file;
    std::string className;
    std::map<std::string, ScriptValue> fields;

    bool Matches(const ScriptBehavior& other) const {
        return file == other.file && className == other.className;
    }
};

using ScriptBehaviors = std::vector<ScriptBehavior>;

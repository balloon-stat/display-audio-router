#include "router.hpp"

#include <cerrno>
#include <cstdlib>
#include <limits>

namespace dar {
namespace {

bool extractLong(const std::string& object, const char* key, long& value) {
    const std::string pattern = std::string("\"") + key + "\"";
    size_t pos = object.find(pattern);
    if (pos == std::string::npos) {
        return false;
    }
    pos = object.find(':', pos + pattern.size());
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;
    while (pos < object.size() &&
           (object[pos] == ' ' || object[pos] == '\t' || object[pos] == '\n' ||
            object[pos] == '\r')) {
        ++pos;
    }
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(object.c_str() + pos, &end, 10);
    if (errno == ERANGE || end == object.c_str() + pos) {
        return false;
    }
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') {
        ++end;
    }
    if (*end != ',' && *end != '}') {
        return false;
    }
    value = parsed;
    return true;
}

bool extractBool(const std::string& object, const char* key, bool& value) {
    const std::string pattern = std::string("\"") + key + "\"";
    size_t pos = object.find(pattern);
    if (pos == std::string::npos) {
        return false;
    }
    pos = object.find(':', pos + pattern.size());
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;
    while (pos < object.size() &&
           (object[pos] == ' ' || object[pos] == '\t' || object[pos] == '\n' ||
            object[pos] == '\r')) {
        ++pos;
    }
    bool parsed = false;
    size_t length = 0;
    if (object.compare(pos, 4, "true") == 0) {
        parsed = true;
        length = 4;
    } else if (object.compare(pos, 5, "false") == 0) {
        parsed = false;
        length = 5;
    } else {
        return false;
    }
    size_t end = pos + length;
    while (end < object.size() &&
           (object[end] == ' ' || object[end] == '\t' ||
            object[end] == '\n' || object[end] == '\r')) {
        ++end;
    }
    if (end >= object.size() ||
        (object[end] != ',' && object[end] != '}')) {
        return false;
    }
    value = parsed;
    return true;
}

}  // namespace

int singleAudibleDisplay(const std::set<int>& audibleDisplays) {
    if (audibleDisplays.size() != 1) {
        return -1;
    }
    return *audibleDisplays.begin();
}

bool parseEdgeAudibleWindows(const std::string& json,
                             std::vector<AudibleWindow>& windows) {
    windows.clear();
    if (json.find("\"edge-audible-windows\"") == std::string::npos) {
        return false;
    }

    const size_t windowsPos = json.find("\"windows\"");
    if (windowsPos == std::string::npos) {
        return false;
    }
    size_t pos = json.find('[', windowsPos);
    if (pos == std::string::npos) {
        return false;
    }
    ++pos;

    bool closedArray = false;
    while (pos < json.size()) {
        while (pos < json.size() &&
               (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' ||
                json[pos] == '\r' || json[pos] == ',')) {
            ++pos;
        }
        if (pos < json.size() && json[pos] == ']') {
            closedArray = true;
            ++pos;
            break;
        }
        if (pos >= json.size() || windows.size() >= 64) {
            return false;
        }
        if (json[pos] != '{') {
            return false;
        }
        const size_t objectStart = pos;
        int depth = 0;
        bool inString = false;
        bool escaped = false;
        for (; pos < json.size(); ++pos) {
            const char ch = json[pos];
            if (inString) {
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == '"') {
                    inString = false;
                }
                continue;
            }
            if (ch == '"') {
                inString = true;
            } else if (ch == '{') {
                ++depth;
            } else if (ch == '}') {
                --depth;
                if (depth == 0) {
                    ++pos;
                    break;
                }
            }
        }
        if (depth != 0) {
            return false;
        }

        const std::string object =
            json.substr(objectStart, pos - objectStart);
        long left = 0;
        long top = 0;
        long width = 0;
        long height = 0;
        bool focused = false;
        constexpr long kCoordinateLimit = 100000;
        if (!extractLong(object, "left", left) ||
            !extractLong(object, "top", top) ||
            !extractLong(object, "width", width) ||
            !extractLong(object, "height", height) ||
            left < -kCoordinateLimit || left > kCoordinateLimit ||
            top < -kCoordinateLimit || top > kCoordinateLimit ||
            width <= 0 || width > kCoordinateLimit || height <= 0 ||
            height > kCoordinateLimit ||
            left > std::numeric_limits<long>::max() - width ||
            top > std::numeric_limits<long>::max() - height) {
            return false;
        }
        if (object.find("\"focused\"") != std::string::npos &&
            !extractBool(object, "focused", focused)) {
            return false;
        }
        windows.push_back({{left, top, left + width, top + height}, focused});
    }
    if (!closedArray) {
        return false;
    }
    // The extension sends sentAt after windows, so only require the outer
    // object to close after the array; do not accept a truncated message.
    const size_t outerClose = json.rfind('}');
    return outerClose != std::string::npos && outerClose >= pos;
}

}  // namespace dar

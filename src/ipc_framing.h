#pragma once

// Framing of requests on the core's Named Pipe: one JSON request per line. A line break that is
// only white space between JSON tokens (a pretty-printed jobs file, for example) must not end the
// request.

#include <string>

namespace pc {

// The request on one line. Valid JSON has no raw line break inside a string (it is written \n),
// so every raw CR or LF is white space between tokens and becomes a space.
inline std::string ToSingleLineRequest(std::string json) {
    for (char& c : json) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    return json;
}

// Position of the line feed that ends the request that begins at `start`, or npos when there is
// none. A line feed inside an object, an array or a string does not end it, so requests of clients
// that do not use ToSingleLineRequest are read whole.
inline size_t FindRequestEnd(const std::string& data, size_t start) {
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    for (size_t i = start; i < data.size(); ++i) {
        const char c = data[i];
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') inString = true;
        else if (c == '{' || c == '[') ++depth;
        else if (c == '}' || c == ']') --depth;
        else if (c == '\n' && depth <= 0) return i;
    }
    return std::string::npos;
}

} // namespace pc

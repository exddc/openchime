#ifndef CHIME_WEBD_SOUND_NAME_H
#define CHIME_WEBD_SOUND_NAME_H

#include <cctype>
#include <string>

#include "oc/util/strings.h"

namespace chime::webd {

inline bool IsSafeSoundName(const std::string &file_name) {
    if (file_name.size() <= 9 || file_name.size() > 128) {
        return false;
    }
    if (file_name.find('/') != std::string::npos || file_name.find('\\') != std::string::npos) {
        return false;
    }
    if (file_name.find("..") != std::string::npos) {
        return false;
    }
    const std::string lowered = oc::util::ToLower(file_name);
    if (!lowered.starts_with("ring-") || !lowered.ends_with(".wav")) {
        return false;
    }
    for (const char c : file_name) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

} // namespace chime::webd

#endif

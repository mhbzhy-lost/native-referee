#pragma once

namespace mega {

enum class MegaStatusCode : int {
    SUCCESS = 0,
    EXECUTING = 1,
    NONE = 2,
    FINISH = 99,
    ADAPTER_NOT_FOUND = 404,
    BIZ_EXP = 499,
    MEGA_EXP = 500
};

} // namespace mega

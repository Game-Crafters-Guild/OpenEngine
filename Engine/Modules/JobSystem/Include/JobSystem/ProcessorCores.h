#pragma once

#include "JobSystem/Types.h"

namespace JobSystem {

/**
 * @brief The physical cores that hold the processors this process may run on (AvailableProcessors). A core
 *        with simultaneous multithreading holds two processors and counts once.
 */
struct ProcessorCores
{
    uint32 Physical = 1; ///< All of them.
    uint32 Fast = 1;     ///< Those of the fastest class: the performance cores of a hybrid processor.

    /**
     * @brief Reads the machine. Where no query exists (Linux, the browser) two processors count as one
     *        core, and each core as a fast one.
     */
    static ProcessorCores Query();
};

} // namespace JobSystem

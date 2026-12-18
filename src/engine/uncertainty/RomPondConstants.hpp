/**
 * @file RomPondConstants.hpp
 * @brief The 2D ROM's pond constants, shared with the 1D outfall store (L-9 spec 3.2):
 *        one definition, not a copy.
 */
#ifndef OPENSWMM_ENGINE_UNCERTAINTY_ROM_POND_CONSTANTS_HPP
#define OPENSWMM_ENGINE_UNCERTAINTY_ROM_POND_CONSTANTS_HPP

namespace openswmm::uncertainty {

inline constexpr double kRomPondDepth = 0.01;   ///< m: a cell belongs to a pond when deeper than this
inline constexpr int kRomPondMaxCells = 5000;   ///< cap: a footprint never spans a whole flooded plain

}  // namespace openswmm::uncertainty

#endif

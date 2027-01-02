#pragma once
/// What app_lines prints, for the app itself and for the checks.
namespace lines_format {
constexpr int kPieces = 4;
constexpr int kLong   = 300;
constexpr int kThread = 6;
constexpr int kLines  = kPieces + 3 + 1 + 1 + 2 * kThread; ///< All of them end with " end"
}

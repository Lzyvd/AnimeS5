// AnimeS5 - Anime4K super resolution.
//
// Builds the shader chain mpv runs for each quality tier, and copies the
// shader files out of the read-only title folder into the writable data
// directory, because mpv loads them by path.
#pragma once

#include <string>
#include <vector>

namespace animes5 {

/// The tiers the settings page offers, matching Kazumi's.
enum class SuperResolutionMode {
    Off = 1,        ///< no shader
    Efficiency = 2, ///< Anime4K S/M models, low cost
    Quality = 3,    ///< Anime4K VL model, needs a strong GPU
};

/// Which shader family to use.
enum class SuperResolutionShader {
    Fragment = 1, ///< the original Anime4K, most compatible
    Compute = 2,  ///< same picture, usually faster; needs compute support
};

/// Reads the stored mode.
SuperResolutionMode superResolutionMode();
/// Reads the stored shader family.
SuperResolutionShader superResolutionShader();

/// Label and description for the settings page.
std::string superResolutionLabel(SuperResolutionMode mode);
std::string superResolutionDescription(SuperResolutionMode mode);
std::string superResolutionShaderLabel(SuperResolutionShader shader);

/// Copies the bundled shaders into the writable data directory. Returns the
/// directory, or "" when the assets are missing.
std::string prepareShaderDirectory();

/// The comma-separated shader chain for a tier, ready for mpv's `glsl-shaders`.
/// Returns "" when the tier is off or the files are not available.
std::string shaderChain(SuperResolutionMode mode, SuperResolutionShader shader);

/// True when the shader files this tier needs are present.
bool shadersAvailable(SuperResolutionMode mode, SuperResolutionShader shader);

}  // namespace animes5

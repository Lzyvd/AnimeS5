// AnimeS5 - Anime4K super resolution implementation.
#include "super_res.hpp"

#include <algorithm>
#include <vector>

#include "../core/logger.hpp"
#include "../core/store.hpp"
#include "../core/util.hpp"

namespace animes5 {
namespace {

/// The shader files that ship with the title, in the assets folder.
const char* kClampHighlights = "Anime4K_Clamp_Highlights.glsl";

/// The model file for a tier and family.
std::string modelFile(SuperResolutionMode mode, SuperResolutionShader shader) {
    const char* size = mode == SuperResolutionMode::Quality ? "VL"
                                                            : (mode == SuperResolutionMode::Efficiency ? "M" : "");
    if (size[0] == '\0') return "";
    // A compute shader on a mobile-class GPU uses the lighter variant.
    const bool compute = shader == SuperResolutionShader::Compute;
    return std::string("Anime4K_Restore_CNN_") + size + (compute ? "_Compute" : "") + ".glsl";
}

}  // namespace

SuperResolutionMode superResolutionMode() {
    const int value = Settings::instance().getInt(settings::kSuperResolutionMode, 1);
    switch (value) {
        case 2: return SuperResolutionMode::Efficiency;
        case 3: return SuperResolutionMode::Quality;
        default: return SuperResolutionMode::Off;
    }
}

SuperResolutionShader superResolutionShader() {
    const int value = Settings::instance().getInt(settings::kSuperResolutionShader, 1);
    return value == 2 ? SuperResolutionShader::Compute : SuperResolutionShader::Fragment;
}

std::string superResolutionLabel(SuperResolutionMode mode) {
    switch (mode) {
        case SuperResolutionMode::Efficiency: return "效率档";
        case SuperResolutionMode::Quality: return "质量档";
        case SuperResolutionMode::Off:
        default: return "关闭";
    }
}

std::string superResolutionDescription(SuperResolutionMode mode) {
    switch (mode) {
        case SuperResolutionMode::Efficiency: return "Anime4K M 模型，开销较低";
        case SuperResolutionMode::Quality: return "Anime4K VL 模型，需要较强图形性能";
        case SuperResolutionMode::Off:
        default: return "";
    }
}

std::string superResolutionShaderLabel(SuperResolutionShader shader) {
    return shader == SuperResolutionShader::Compute ? "计算着色器" : "片段着色器";
}

std::string prepareShaderDirectory() {
    const std::string source = paths::assetsRoot() + "/shaders";
    const std::string target = paths::dataRoot() + "/shaders";
    if (!fsutil::ensureDirectory(target)) return "";

    // The title folder is read-only, so the shaders are copied out once and
    // only when they changed. A console may deny directory enumeration on the
    // title's resources, so the shipped files are listed explicitly when the
    // directory cannot be read.
    std::vector<std::string> names = fsutil::listDirectory(source);
    if (names.empty()) {
        names = {"Anime4K_Clamp_Highlights.glsl",
                 "Anime4K_Restore_CNN_M_Compute.glsl",
                 "Anime4K_Restore_CNN_M_Compute_Mobile.glsl",
                 "Anime4K_Restore_CNN_M.glsl",
                 "Anime4K_Restore_CNN_S_Compute.glsl",
                 "Anime4K_Restore_CNN_S_Compute_Mobile.glsl",
                 "Anime4K_Restore_CNN_S.glsl",
                 "Anime4K_Restore_CNN_VL_Compute.glsl",
                 "Anime4K_Restore_CNN_VL_Compute_Mobile.glsl",
                 "Anime4K_Restore_CNN_VL.glsl"};
    }
    int copied = 0;
    for (const auto& name : names) {
        if (!endsWith(name, ".glsl")) continue;
        const std::string from = source + "/" + name;
        const std::string to = target + "/" + name;

        // Reading the file is the existence check: stat/access on the title
        // image can be refused on the console even when the read succeeds.
        std::string content;
        if (!fsutil::readFile(from, content) || content.empty()) continue;
        ++copied;

        std::string existing;
        if (fsutil::readFile(to, existing) && existing == content) continue;
        fsutil::writeFileAtomic(to, content);
    }
    if (copied == 0) {
        Logger::instance().warn("superres", "shader assets missing at " + source);
        return "";
    }
    return target;
}

bool shadersAvailable(SuperResolutionMode mode, SuperResolutionShader shader) {
    if (mode == SuperResolutionMode::Off) return false;
    const std::string directory = paths::dataRoot() + "/shaders";
    const std::string model = modelFile(mode, shader);
    if (model.empty()) return false;
    return fsutil::exists(directory + "/" + model) &&
           fsutil::exists(directory + "/" + kClampHighlights);
}

std::string shaderChain(SuperResolutionMode mode, SuperResolutionShader shader) {
    if (mode == SuperResolutionMode::Off) return "";

    const std::string directory = prepareShaderDirectory();
    if (directory.empty()) return "";

    const std::string model = modelFile(mode, shader);
    if (model.empty()) return "";

    const std::string clampPath = directory + "/" + kClampHighlights;
    const std::string modelPath = directory + "/" + model;
    if (!fsutil::exists(clampPath) || !fsutil::exists(modelPath)) {
        Logger::instance().warn("superres", "shader files missing for the selected tier");
        return "";
    }

    // The clamp pass runs first: it keeps the highlights from ringing, which
    // is what Anime4K's own presets do.
    std::vector<std::string> chain;
    chain.push_back(clampPath);
    chain.push_back(modelPath);
    if (mode == SuperResolutionMode::Quality) {
        // The quality tier runs the model twice, which is what makes VL worth
        // its cost on a strong GPU.
        chain.push_back(modelPath);
    }

    Logger::instance().info("superres", "shader chain: " + std::to_string(chain.size()) + " passes");
    return join(chain, ",");
}

}  // namespace animes5

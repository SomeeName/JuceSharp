#pragma once

// Checks a capture file before NeuralAudio reads it. NeuralAudio reads the
// weights of an LSTM without looking at the end of the list, and it walks some
// parts of a file with one call per level. So a damaged or hostile file could
// load with whatever is in memory, or overflow the stack, which no catch can
// stop. Only NamAmpModule.cpp may include this: it needs NeuralAudio's json.hpp.

#include "json.hpp"

#include <cstddef>
#include <filesystem>

namespace dcrig::namfile
{

// Real captures nest about 10 levels deep.
constexpr int kMaxLevels = 64;

// Never goes deeper than `levels` itself.
inline bool nestsAtMost(const nlohmann::json& node, int levels)
{
    if (! node.is_structured()) return true;
    if (levels <= 0) return false;
    for (const auto& child : node)
        if (! nestsAtMost(child, levels - 1)) return false;
    return true;
}

/// An optional whole number of at least 1 that defaults to 1.
inline double countOr1(const nlohmann::json& config, const char* name)
{
    const auto it = config.find(name);
    return it != config.end() && it->is_number() && it->get<double>() > 1.0 ? it->get<double>() : 1.0;
}

/// A .nam file: one flat list of weights per model. A model can contain others,
/// and only those places are looked at. The metadata may say anything.
inline bool namLstmsAreComplete(const nlohmann::json& model)
{
    if (! model.is_object()) return true;
    const auto config = model.find("config");
    if (config == model.end() || ! config->is_object()) return true;

    if (model.value("architecture", nlohmann::json()) == "LSTM")
    {
        const double layers = config->at("num_layers").get<double>();
        const double hidden = config->at("hidden_size").get<double>();
        if (! (layers >= 1.0) || ! (hidden >= 1.0)) return false;
        // Per layer: four gates over its input and the hidden state, their
        // biases, and the two start states. Then the output layer.
        const double needed = 4.0 * hidden * (countOr1(*config, "input_size") + hidden)
                              + (layers - 1.0) * 4.0 * hidden * (hidden + hidden)
                              + layers * 6.0 * hidden
                              + countOr1(*config, "out_channels") * (hidden + 1.0);
        return (double) model.at("weights").size() >= needed;
    }

    if (const auto parts = config->find("submodels"); parts != config->end())
        for (const auto& part : *parts)
            if (part.is_object() && part.contains("model") && ! namLstmsAreComplete(part.at("model"))) return false;
    if (const auto parts = config->find("models"); parts != config->end())
        for (const auto& part : *parts)
            if (! namLstmsAreComplete(part)) return false;
    const auto condition = config->find("condition_dsp");
    return condition == config->end() || namLstmsAreComplete(*condition);
}

/// The values in a list, with all lists inside it.
inline double valuesIn(const nlohmann::json& list)
{
    if (! list.is_array()) return 1.0;
    double sum = 0.0;
    for (const auto& item : list) sum += valuesIn(item);
    return sum;
}

/// A layer's own size: the last number of its "shape". 0 if there is none.
inline double layerSize(const nlohmann::json& layer)
{
    const auto& shape = layer.at("shape");
    if (! shape.is_array() || shape.empty() || ! shape.back().is_number()) return 0.0;
    return shape.back().get<double>();
}

/// An .aidax or .json file: a list of layers, each with its own lists of
/// weights. An LSTM layer has them for its input, its state and the biases.
inline bool layeredLstmsAreComplete(const nlohmann::json& file)
{
    const auto& layers = file.at("layers");
    if (! layers.is_array() || layers.empty()) return false;

    // LSTM layers and one dense layer: NeuralAudio reads these itself and gives
    // every layer the size of the first one. Others go to RTNeural.
    bool plain = layers.back().at("type") == "dense";
    for (std::size_t i = 0; i + 1 < layers.size(); ++i) plain = plain && layers[i].at("type") == "lstm";

    double lstmSize = 0.0; // of the LSTM layer just before, 0 for another type
    for (const auto& layer : layers)
    {
        const double size = layerSize(layer);
        if (! (size >= 1.0)) return false;
        const auto& type = layer.at("type");
        if (type == "lstm")
        {
            const auto& weights = layer.at("weights");
            if (plain && lstmSize > 0.0 && size != lstmSize) return false;
            const double input = lstmSize > 0.0 ? lstmSize : 1.0;
            if (valuesIn(weights.at(0)) < 4.0 * size * input
                || valuesIn(weights.at(1)) < 4.0 * size * size
                || valuesIn(weights.at(2)) < 4.0 * size) return false;
            lstmSize = size;
        }
        else
        {
            if (lstmSize > 0.0 && type == "dense")
            {
                const auto& weights = layer.at("weights");
                if (valuesIn(weights.at(0)) < lstmSize * size) return false;
                if (weights.size() > 1 && valuesIn(weights.at(1)) < size) return false;
            }
            lstmSize = 0.0;
        }
    }
    return true;
}

/// False for a file NeuralAudio must not see. Throws on a file that lacks a
/// part it needs, which means the same.
inline bool isSafeToLoad(const nlohmann::json& file, const std::filesystem::path& extension)
{
    if (! nestsAtMost(file, kMaxLevels)) return false;
    return extension == ".nam" ? namLstmsAreComplete(file) : layeredLstmsAreComplete(file);
}

} // namespace dcrig::namfile

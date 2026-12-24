#include "RuntimeOptions.h"
#include <stdexcept>

RuntimeOptions RuntimeOptions::Parse(const std::vector<std::string>& args) {
    RuntimeOptions result;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto& arg = args[i];
        auto value = [&]() -> std::string {
            if (++i >= args.size()) throw std::invalid_argument("Missing value for " + arg);
            return args[i];
        };
        auto number = [&](size_t min, size_t max) {
            const auto text = value(); size_t used = 0;
            if (text.empty() || text[0] == '-') throw std::invalid_argument("Invalid number for " + arg);
            const auto n = std::stoull(text, &used);
            if (used != text.size() || n < min || n > max) throw std::invalid_argument("Out-of-range number for " + arg);
            return static_cast<size_t>(n);
        };
        if (arg == "--material-benchmark") result.materialBenchmark = true;
        else if (arg == "--baseline") result.baseline = true;
        else if (arg == "--serial-render-prep") result.serialRenderPreparation = true;
        else if (arg == "--no-vsync") result.vsync = false;
        else if (arg == "--workers") result.workers = number(1, 128);
        else if (arg == "--stream-workers") result.streamingWorkers = number(1, 8);
        else if (arg == "--entities") result.entities = number(1, 30000);
        else if (arg == "--warmup-frames") result.warmupFrames = number(0, 100000);
        else if (arg == "--measure-frames") result.measureFrames = number(1, 1000000);
        else if (arg == "--load-frame") result.loadFrame = number(0, 1000000);
        else if (arg == "--quit-frame") result.quitFrame = number(1, 1000000);
        else if (arg == "--benchmark-output") result.benchmarkOutput = value();
        else if (arg == "--project-root") result.projectRoot = value();
        else throw std::invalid_argument("Unknown argument: " + arg);
    }
    if (result.materialBenchmark && (!result.entities || result.benchmarkOutput.empty()))
        throw std::invalid_argument("--material-benchmark requires --entities and --benchmark-output");
    return result;
}

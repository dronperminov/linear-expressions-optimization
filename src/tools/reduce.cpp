#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <omp.h>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include <leo/leo.h>

#include "../cli/arg_parser.h"
#include "../io/expressions_reader.h"
#include "../io/expressions_readers/sms_expressions_reader.h"
#include "../io/expressions_readers/txt_expressions_reader.h"
#include "../utils.h"

using namespace leo;

void addArguments(ArgParser& parser) {
    parser.add("--threads", "-t", ArgType::Natural, "Number of OpenMP threads to use", std::to_string(omp_get_max_threads()));
    parser.add("--seed", "-s", ArgType::UInt, "Random seed; 0 uses a time-based seed", "0");
    parser.add("--quiet", "-q", ArgType::Flag, "Suppress all output to stdout (explicit --print-* options still print)");

    parser.addSection("Input / output");
    parser.add("--input-path", "-i", ArgType::Path, "Input file with linear expressions", "", true);
    parser.add("--output-path", "-o", ArgType::Path, "Output file path, or \"stdout\" to print the solution", "output.txt");
    parser.addChoices("--format", "-f", ArgType::String, "Output format for the solution", {"slp", "txt", "json", "auto"}, "auto");

    parser.addSection("Solving strategy");
    parser.add("--rounds", "-r", ArgType::Natural, "Number of rounds; each next round tries to improve solutions of the previous one", "1");
    parser.add("--bound-by-best", "-b", ArgType::Flag, "Stop any solver that cannot beat the best solution found so far");
    parser.add("--try-transpose", "-T", ArgType::Flag, "Additionally try solving the transposed system, then transpose the solution back");
    parser.add("--cse-first-round-only", ArgType::Flag, "Run CSE solvers only in the first round, later rounds use only vector covering solvers");
    parser.add("--substitutions-ratio", ArgType::Ratio, "Share of tasks that start from substitutions sampled from earlier solutions (rounds after the first)", "0.25");
    parser.add("--vectors-ratio", ArgType::Ratio, "Share of tasks that start from the vectors of an earlier solution with a few removed (rounds after the first)", "0.7");
    parser.add("--min-additions-ratio", ArgType::Ratio, "Minimum length of the starting substitutions, as a share of the best solution's additions", "0.1");
    parser.add("--max-additions-ratio", ArgType::Ratio, "Maximum length of the starting substitutions, as a share of the best solution's additions", "0.5");
    parser.add("--min-remove-vectors", ArgType::Natural, "Minimum number of intermediate vectors removed from the starting solution", "1");
    parser.add("--max-remove-vectors", ArgType::Natural, "Maximum number of intermediate vectors removed from the starting solution", "8");

    parser.addSection("Vector covering solver");
    parser.add("--vec-iterations", ArgType::UInt, "Number of iterations (0 disables solver)", "10");
    parser.addChoices("--vec-preset", ArgType::String, "Strategies preset", {"default", "distance", "all"}, "distance");
    parser.addChoices("--vec-sampling", ArgType::String, "\"sample\": random strategy per iteration; \"each\": every strategy, all iterations", {"sample", "each"}, "sample");
    parser.add("--vec-add-target-pairs", ArgType::Flag, "Precompute target vectors reachable with one addition or subtraction (xi +/- xj)");
    parser.add("--vec-max-time", ArgType::Real, "Max computation time of the solver in seconds; 0 means unlimited", "0");

    parser.addSection("Common subexpression (CSE) solver");
    parser.add("--cse-iterations", ArgType::UInt, "Number of iterations (0 disables solver)", "100");
    parser.addChoices("--cse-preset", ArgType::String, "Strategies preset", {"vanilla", "potential", "intersections", "all"}, "all");
    parser.addChoices("--cse-sampling", ArgType::String, "\"sample\": random strategy per iteration; \"each\": every strategy, all iterations", {"sample", "each"}, "sample");
    parser.add("--cse-max-time", ArgType::Real, "Max computation time of the solver in seconds; 0 means unlimited", "0");

    parser.addSection("Refinement");
    parser.add("--exchange-max-remove", ArgType::Natural, "Maximum number of invermediate vectors removed in one exchange (0 disables refinement)", "0");
    parser.add("--exchange-slack", ArgType::Natural, "Also refine solutions with up to this many additions above the best one", "1");
    parser.add("--exchange-max-time", ArgType::Real, "Time limit in seconds for one solution refinement", "10");

    parser.addSection("Post-processing");
    parser.add("--inline-substitutions", ArgType::Flag, "Inline substitutions that occur only once");
    parser.add("--optimize-inversions", ArgType::Flag, "Optimize the number of sign inversions in the solution");
    parser.add("--validate", ArgType::Flag, "Validate the resulting solution");

    parser.addSection("Diagnostics");
    parser.add("--print-args", ArgType::Flag, "Print parsed command-line arguments to stdout");
    parser.add("--print-system-stats", ArgType::Flag, "Print statistics of the parsed system of expressions");
    parser.add("--print-rounds-stats", ArgType::Flag, "Print the best result after each round (only if rounds > 1)");
    parser.add("--print-all", "-p", ArgType::Flag, "Print all diagnostics (equivalent to --print-args --print-system-stats --print-rounds-stats)");
}

StrategyPool getVectorCoveringStrategies(const ExpressionsSystem& expressionsSystem, const ArgParser& parser) {
    if (expressionsSystem.isHorizontal())
        return StrategyPool();

    vec::Parameters parameters;
    parameters.maxAbsValue = expressionsSystem.getMaxAbsValue();
    parameters.naiveFallback = false;
    parameters.removeUnused = true;
    parameters.ignoreUnusedInBound = false;
    parameters.addTargetPairs = parser.isSet("--vec-add-target-pairs");
    parameters.maxTimeInSeconds = std::stod(parser["--vec-max-time"]);

    std::string preset = parser["--vec-preset"];

    if (preset == "default")
        return presets::vectorCoveringDefault(parameters);

    if (preset == "distance")
        return presets::vectorCoveringDistance(parameters);

    return presets::vectorCoveringAll(parameters);
}

StrategyPool getCommonSubexpressionStrategies(const ArgParser& parser) {
    cse::Parameters parameters;
    parameters.maxTimeInSeconds = std::stod(parser["--cse-max-time"]);

    std::string preset = parser["--cse-preset"];

    if (preset == "vanilla")
        return presets::cseVanilla(parameters);

    if (preset == "potential")
        return presets::csePotential(parameters);

    if (preset == "intersections")
        return presets::cseIntersections(parameters);

    return presets::cseAll(parameters);
}

TaskPool initTasks(const ExpressionsSystem& expressionsSystem, const ArgParser& parser, std::mt19937& generator, size_t round) {
    TaskPool tasks;

    size_t vecIterations = std::stoull(parser["--vec-iterations"]);
    StrategyPool vecStrategies = getVectorCoveringStrategies(expressionsSystem, parser);

    if (parser["--vec-sampling"] == "sample")
        tasks.add(vecStrategies.sample(vecIterations, generator));
    else
        tasks.add(vecStrategies.each(vecIterations, generator));

    if (round == 0 || !parser.isSet("--cse-first-round-only")) {
        size_t cseIterations = std::stoull(parser["--cse-iterations"]);
        StrategyPool cseStrategies = getCommonSubexpressionStrategies(parser);

        if (parser["--cse-sampling"] == "sample")
            tasks.add(cseStrategies.sample(cseIterations, generator));
        else
            tasks.add(cseStrategies.each(cseIterations, generator));
    }

    return tasks;
}

ReduceParameters getReduceParameters(const ArgParser& parser) {
    ReduceParameters parameters;
    parameters.boundByBest = parser.isSet("--bound-by-best");
    parameters.substitutionsRatio = std::stod(parser["--substitutions-ratio"]);
    parameters.vectorsRatio = std::stod(parser["--vectors-ratio"]);
    parameters.minAdditionsRatio = std::stod(parser["--min-additions-ratio"]);
    parameters.maxAdditionsRatio = std::stod(parser["--max-additions-ratio"]);
    parameters.minRemoveVectors = std::stod(parser["--min-remove-vectors"]);
    parameters.maxRemoveVectors = std::stod(parser["--max-remove-vectors"]);

    if (parameters.minAdditionsRatio > parameters.maxAdditionsRatio)
        std::swap(parameters.minAdditionsRatio, parameters.maxAdditionsRatio);

    if (parameters.minRemoveVectors > parameters.maxRemoveVectors)
        std::swap(parameters.minRemoveVectors, parameters.maxRemoveVectors);

    return parameters;
}

RefineParameters getRefineParameters(const ArgParser& parser) {
    RefineParameters parameters;
    parameters.maxRemoved = std::stoull(parser["--exchange-max-remove"]);
    parameters.slack = std::stoull(parser["--exchange-slack"]);
    parameters.maxTimeInSeconds = std::stod(parser["--exchange-max-time"]);

    return parameters;
}

void printParsedArguments(const ArgParser& parser, uint32_t seed) {
    size_t threads = std::stoull(parser["--threads"]);

    size_t rounds = std::stoull(parser["--rounds"]);

    ReduceParameters reduce = getReduceParameters(parser);
    RefineParameters refine = getRefineParameters(parser);

    double scratchRatio = std::max(0.0, 1.0 - reduce.substitutionsRatio - reduce.vectorsRatio);

    size_t vecIterations = std::stoull(parser["--vec-iterations"]);
    size_t cseIterations = std::stoull(parser["--cse-iterations"]);

    double vecMaxTime = std::stod(parser["--vec-max-time"]);
    double cseMaxTime = std::stod(parser["--cse-max-time"]);

    std::cout << "Parsed parameters:" << std::endl;
    std::cout << "- threads: " << threads << std::endl;
    std::cout << "- random seed: " << seed << std::endl;
    std::cout << std::endl;
    std::cout << "Input / output:" << std::endl;
    std::cout << "- input path: " << parser["--input-path"] << std::endl;
    std::cout << "- output path: " << parser["--output-path"] << std::endl;
    std::cout << "- output format: " << parser["--format"] << std::endl;
    std::cout << std::endl;
    std::cout << "Solving strategy:" << std::endl;
    std::cout << "- rounds: " << rounds << std::endl;
    std::cout << "- use CSE only on first round: " << (parser.isSet("--cse-first-round-only") ? "yes" : "no") << std::endl;
    std::cout << "- try transposing: " << (parser.isSet("--try-transpose") ? "yes" : "no") << std::endl;
    std::cout << "- bound by best: " << (parser.isSet("--bound-by-best") ? "yes" : "no") << std::endl;
    std::cout << "- start ratios (scratch / substitutions / vectors): " << scratchRatio << " / " << reduce.substitutionsRatio << " / " << reduce.vectorsRatio << std::endl;
    std::cout << "- additions ratios: " << reduce.minAdditionsRatio << " .. " << reduce.maxAdditionsRatio << std::endl;
    std::cout << "- remove vectors: " << reduce.minRemoveVectors << " .. " << reduce.maxRemoveVectors << std::endl;
    std::cout << std::endl;
    std::cout << "- Vector covering solver:";
    if (vecIterations > 0) {
        std::cout << std::endl;
        std::cout << "  - add target pairs: " << (parser.isSet("--vec-add-target-pairs") ? "yes" : "no") << std::endl;
        std::cout << "  - preset: " << parser["--vec-preset"] << std::endl;
        std::cout << "  - iterations: " << vecIterations << std::endl;
        std::cout << "  - sampling strategy: " << parser["--vec-sampling"] << std::endl;
        std::cout << "  - max time: " << formatTimeInSeconds(vecMaxTime) << std::endl;
    }
    else {
        std::cout << " disabled" << std::endl;
    }

    std::cout << std::endl;
    std::cout << "- Common subexpression (CSE) solver:";
    if (cseIterations > 0) {
        std::cout << std::endl;
        std::cout << "  - preset: " << parser["--cse-preset"] << std::endl;
        std::cout << "  - iterations: " << cseIterations << std::endl;
        std::cout << "  - sampling strategy: " << parser["--cse-sampling"] << std::endl;
        std::cout << "  - max time: " << formatTimeInSeconds(cseMaxTime) << std::endl;
    }
    else {
        std::cout << " disabled" << std::endl;
    }

    std::cout << std::endl;
    std::cout << "Refinement:";
    if (refine.maxRemoved > 0) {
        std::cout << std::endl;
        std::cout << "- exchange max remove: " << refine.maxRemoved << std::endl;
        std::cout << "- exchange slack: " << refine.slack << std::endl;
        std::cout << "- exchange max time: " << formatTimeInSeconds(refine.maxTimeInSeconds) << std::endl;
    }
    else {
        std::cout << " disabled" << std::endl;
    }

    std::cout << std::endl;
    std::cout << "Post-processing:" << std::endl;
    std::cout << "- inline substitutions: " << (parser.isSet("--inline-substitutions") ? "yes" : "no") << std::endl;
    std::cout << "- optimize inversions: " << (parser.isSet("--optimize-inversions") ? "yes" : "no") << std::endl;
    std::cout << "- validate solution: " << (parser.isSet("--validate") ? "yes" : "no") << std::endl;
    std::cout << std::endl;
}

Solution reduce(const ExpressionsSystem& expressionsSystem, const ArgParser& parser, std::mt19937& generator) {
    size_t threads = std::stoull(parser["--threads"]);

    Reducer reducer(threads);
    reducer.addGroup(expressionsSystem);

    std::optional<ExpressionsSystem> transposedSystem;
    if (parser.isSet("--try-transpose")) {
        transposedSystem.emplace(expressionsSystem.getTransposedExpressions());
        reducer.addGroup(*transposedSystem);
    }

    size_t lowerBound = expressionsSystem.getAdditionsLowerBound();
    size_t rounds = std::stoull(parser["--rounds"]);
    bool needPrint = rounds > 1 && (parser.isSet("--print-rounds-stats") || parser.isSet("--print-all"));

    ReduceParameters reduceParameters = getReduceParameters(parser);
    RefineParameters refineParameters = getRefineParameters(parser);

    Solution bestSolution = reducer.getSolution(0);
    size_t bestAdditions = bestSolution.getAdditions();
    std::string strategyName = reducer.getStrategyName(0);

    if (bestAdditions > lowerBound && needPrint)
        std::cout << "Optimization rounds" << std::endl;

    for (size_t round = 0; round < rounds && bestAdditions > lowerBound; round++) {
        auto t1 = std::chrono::steady_clock::now();
        std::vector<TaskPool> pools;
        pools.push_back(initTasks(expressionsSystem, parser, generator, round));
        bool haveTasks = !pools[0].empty();

        if (transposedSystem) {
            pools.push_back(initTasks(*transposedSystem, parser, generator, round));
            haveTasks = haveTasks || !pools[1].empty();
        }

        if (!haveTasks)
            break;

        reducer.reduce(pools, reduceParameters);
        reducer.refine(refineParameters);

        Solution solution = reducer.getSolution(0);
        size_t additions = solution.getAdditions();
        size_t solutionsCount = reducer.getSolutionsCount(0);

        if (additions < bestAdditions) {
            bestSolution = solution;
            bestAdditions = additions;
            strategyName = reducer.getStrategyName(0);
        }

        if (transposedSystem) {
            SolutionTransposer transposer;
            Solution transposed = transposer.transpose(reducer.getSolution(1));
            additions = transposed.getAdditions();
            solutionsCount += reducer.getSolutionsCount(1);

            if (additions < bestAdditions) {
                bestSolution = transposed;
                bestAdditions = additions;
                strategyName = reducer.getStrategyName(1) + " (transposed)";
            }
        }

        auto t2 = std::chrono::steady_clock::now();

        if (needPrint) {
            std::cout << "- round " << (round + 1) << ": " << bestAdditions << " additions (" << strategyName << ")";
            std::cout << ", solutions: " << solutionsCount;
            std::cout << ", elapsed: " << formatDuration(t2 - t1);
            std::cout << std::endl;
        }
    }

    if (!parser.isSet("--quiet")) {
        std::cout << "Solution:" << std::endl;
        std::cout << "- solution has " << bestAdditions << " additions" << std::endl;

        if (bestAdditions <= lowerBound)
            std::cout << "- solution is optimal" << std::endl;

        std::cout << "- best strategy: " << strategyName << std::endl;
    }

    return bestSolution;
}

Solution inlineSubstitutions(const Solution& solution, const ArgParser& parser) {
    SolutionSubstitutionInliner inliner;
    Solution optimized = inliner.optimize(solution);

    size_t substitutionsBefore = solution.substitutions.size();
    size_t substitutionsAfter = optimized.substitutions.size();

    size_t additionsBefore = solution.getAdditions();
    size_t additionsAfter = optimized.getAdditions();

    if (!parser.isSet("--quiet")) {
        std::cout << "- number of substitutions ";

        if (substitutionsAfter < substitutionsBefore) {
            std::cout << "reduced from " << substitutionsBefore << " to " << substitutionsAfter;
        }
        else {
            std::cout << "remained unchanged: " << substitutionsBefore;
        }

        if (additionsBefore != additionsAfter)
            std::cout << ", additions changed to " << additionsAfter;

        std::cout << std::endl;
    }

    return optimized;
}

Solution optimizeInversions(const Solution& solution, const ArgParser& parser, std::mt19937& generator) {
    SolutionSignOptimizer optimizer;
    Solution optimized = optimizer.optimize(solution, generator);

    size_t inversionsBefore = solution.getInversions();
    size_t inversionsAfter = optimized.getInversions();

    if (!parser.isSet("--quiet")) {
        std::cout << "- number of sign inversions ";

        if (inversionsAfter < inversionsBefore) {
            std::cout << "reduced from " << inversionsBefore << " to " << inversionsAfter << std::endl;
        }
        else {
            std::cout << "remained unchanged: " << inversionsBefore << std::endl;
        }
    }

    return optimized;
}

std::unique_ptr<SolutionFormatter> getFormatter(const std::string& path, const std::string& format) {
    std::string detectedFormat = format;

    if (format == "auto") {
        std::string extension = std::filesystem::path(path).extension().string();
        detectedFormat = extension.empty() ? "" : extension.substr(1);
    }

    if (detectedFormat == "slp" )
        return std::make_unique<SlpSolutionFormatter>("i", "o", "t", 0);

    if (detectedFormat == "txt")
        return std::make_unique<PlainTextSolutionFormatter>("x", "y", "x", 1);

    if (detectedFormat == "json")
        return std::make_unique<JsonSolutionFormatter>();

    throw std::runtime_error("unsupported output format: \"" + detectedFormat + "\", expected one of: slp, txt, json");
}

std::unique_ptr<ExpressionsReader> getExpressionsReader(const std::string& path) {
    std::string extension = std::filesystem::path(path).extension().string();

    if (extension == ".sms")
        return std::make_unique<SmsExpressionsReader>();

    return std::make_unique<TxtExpressionsReader>();
}

void createParentDirectories(const std::filesystem::path& path) {
    std::filesystem::path parent = path.parent_path();
    if (parent.empty())
        return;

    std::error_code ec;
    std::filesystem::create_directories(parent, ec);

    if (!ec)
        return;

    throw std::runtime_error("Unable to create parent directory for \"" + path.string() + "\"");
}

std::string replaceTemplates(const std::string& path, const Solution& solution) {
    std::string additions = std::to_string(solution.getAdditions());
    std::string inversions = std::to_string(solution.getInversions());
    std::string substitutions = std::to_string(solution.substitutions.size());
    std::string dimension = std::to_string(solution.dimension);

    std::string replaced = replace(path, "{additions}", additions);
    replaced = replace(replaced, "{inversions}", inversions);
    replaced = replace(replaced, "{substitutions}", substitutions);
    replaced = replace(replaced, "{dimension}", dimension);

    return replaced;
}

int main(int argc, char** argv) {
    ArgParser parser("reduce", "Minimize the number of additions and subtractions required to evaluate a system of linear expressions.");
    addArguments(parser);

    if (!parser.parse(argc, argv))
        return 0;

    if (parser["--output-path"] == "stdout" && parser["--format"] == "auto") {
        std::cerr << "Format \"auto\" cannot be used with stdout. Specify the format explicitly." << std::endl;
        return -1;
    }

    if (std::stod(parser["--substitutions-ratio"]) + std::stod(parser["--vectors-ratio"]) > 1.0) {
        std::cerr << "Error: the sum of --substitutions-ratio and --vectors-ratio must be at most 1.0; decrease one of them" << std::endl;
        return -1;
    }

    uint32_t seed = std::stoul(parser["--seed"]);
    if (seed == 0)
        seed = time(0);

    if (parser.isSet("--print-args") || parser.isSet("--print-all"))
        printParsedArguments(parser, seed);

    std::string inputPath = parser["--input-path"];
    std::string outputPath = parser["--output-path"];
    std::mt19937 generator(seed);

    try {
        std::unique_ptr<SolutionFormatter> formatter = getFormatter(outputPath, parser["--format"]);
        std::unique_ptr<ExpressionsReader> reader = getExpressionsReader(inputPath);

        ExpressionsSystem expressionsSystem = reader->read(inputPath);

        if (parser.isSet("--print-system-stats") || parser.isSet("--print-all")) {
            std::cout << "Read system of expressions:" << std::endl;
            expressionsSystem.describe(std::cout);
            std::cout << std::endl;
        }

        auto t1 = std::chrono::steady_clock::now();
        Solution solution = reduce(expressionsSystem, parser, generator);

        if (parser.isSet("--inline-substitutions"))
            solution = inlineSubstitutions(solution, parser);

        if (parser.isSet("--optimize-inversions"))
            solution = optimizeInversions(solution, parser, generator);

        auto t2 = std::chrono::steady_clock::now();

        if (parser.isSet("--validate")) {
            if (!expressionsSystem.validateSolution(solution))
                throw std::runtime_error("solution is not valid");

            if (!parser.isSet("--quiet"))
                std::cout << "- solution is valid" << std::endl;
        }

        if (!parser.isSet("--quiet"))
            std::cout << "- elapsed " << formatDuration(t2 - t1) << std::endl;

        if (outputPath == "stdout") {
            formatter->format(std::cout, solution);
        }
        else {
            std::string replacedPath = replaceTemplates(outputPath, solution);
            createParentDirectories(replacedPath);

            std::ofstream fout(replacedPath);
            formatter->format(fout, solution);
            fout.close();

            if (!parser.isSet("--quiet"))
                std::cout << "- saved to \"" << replacedPath << "\"" << std::endl;
        }
    }
    catch (const std::exception& exception) {
        std::cerr << "Error: " << exception.what() << std::endl;
        return -1;
    }

    return 0;
}

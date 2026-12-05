#include "cpp_transpiler.h"
#include "prepross.h"
#include "RuntimeValue.cpp"
#include "analyzer.cpp"
#include "cpp_transpiler.cpp"

#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

static void print_usage(std::ostream &out)
{
    out << "SandScript to Qt C++ transpiler 3.1.3\n"
        << "Usage: SandTranslator [--help] [--version] [-o output.cpp] script.sand\n"
        << "If -o is omitted, output is written beside the script with a .cpp extension.\n";
}

int main(int argc, char *argv[])
{
    std::string inputPath;
    std::string outputPath;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h")
        {
            print_usage(std::cout);
            return 0;
        }
        if (arg == "--version")
        {
            std::cout << "SandScript to Qt C++ transpiler 3.1.3\n";
            return 0;
        }
        if (arg == "-o" || arg == "--output")
        {
            if (i + 1 >= argc)
            {
                std::cerr << "Error: " << arg << " requires an output path\n";
                return 2;
            }
            outputPath = argv[++i];
            continue;
        }
        if (!arg.empty() && arg[0] == '-')
        {
            std::cerr << "Error: unknown option " << arg << "\n";
            return 2;
        }
        if (!inputPath.empty())
        {
            std::cerr << "Error: only one input script can be translated at a time\n";
            return 2;
        }
        inputPath = arg;
    }

    if (inputPath.empty())
    {
        print_usage(std::cerr);
        return 2;
    }

    const fs::path inputFile = fs::absolute(fs::path(inputPath)).lexically_normal();
    if (outputPath.empty())
    {
        fs::path defaultOutput = inputFile;
        defaultOutput.replace_extension(".cpp");
        outputPath = defaultOutput.string();
    }
    const fs::path outputFile = fs::absolute(fs::path(outputPath)).lexically_normal();
    if (inputFile == outputFile)
    {
        std::cerr << "Error: output path must not overwrite the SandScript input\n";
        return 2;
    }

    std::ifstream input(inputFile, std::ios::binary);
    if (!input)
    {
        std::cerr << "Error: cannot open input file " << inputFile.string() << "\n";
        return 1;
    }
    std::ostringstream sourceBuffer;
    sourceBuffer << input.rdbuf();
    if (input.bad())
    {
        std::cerr << "Error: failed while reading input file " << inputFile.string() << "\n";
        return 1;
    }

    try
    {
        const std::string source = preprocess_source(sourceBuffer.str(), fs::absolute(argv[0]));
        auto program = parse_source(source);
        const std::string cppSource = transpile_to_qt_cpp(
            program.get(), inputFile, fs::absolute(argv[0]));

        std::ofstream output(outputFile, std::ios::binary | std::ios::trunc);
        if (!output)
        {
            std::cerr << "Error: cannot create output file " << outputFile.string() << "\n";
            return 1;
        }
        output << cppSource;
        output.close();
        if (!output)
        {
            std::cerr << "Error: failed while writing output file " << outputFile.string() << "\n";
            return 1;
        }
        std::cout << "Generated Qt C++: " << outputFile.string() << "\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "Translation failed: " << error.what() << "\n";
        return 1;
    }
}

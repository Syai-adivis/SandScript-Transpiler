#ifndef CPP_TRANSPILER_H
#define CPP_TRANSPILER_H

#include "analyzer.h"
#include <filesystem>

std::string transpile_to_qt_cpp(ASTNode *program);
std::string transpile_to_qt_cpp(ASTNode *program,
                                const std::filesystem::path &inputPath,
                                const std::filesystem::path &executablePath);

#endif

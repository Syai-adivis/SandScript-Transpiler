#include "cpp_transpiler.h"
#include "prepross.h"

#include <fstream>

namespace
{
std::string cpp_string(const std::string &value)
{
    std::ostringstream out;
    out << '"';
    for (unsigned char ch : value)
    {
        switch (ch)
        {
        case '\\':
            out << "\\\\";
            break;
        case '"':
            out << "\\\"";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (ch < 0x20)
            {
                out << '\\' << static_cast<char>('0' + ((ch >> 6) & 7))
                    << static_cast<char>('0' + ((ch >> 3) & 7))
                    << static_cast<char>('0' + (ch & 7));
            }
            else
            {
                out << static_cast<char>(ch);
            }
        }
    }
    out << '"';
    return out.str();
}

class CppTranspiler
{
public:
    std::string translate(ASTNode *program, const std::filesystem::path &inputPath,
                          const std::filesystem::path &executablePath)
    {
        if (!program || program->kind != ASTNode::PROGRAM)
            throw std::runtime_error("expected a SandScript program");
        expandImports(program, inputPath, executablePath, {});
        collectFunctions(program);
        validateTypes(program);
        const bool hasWidgets = containsWidgets(program);
        std::ostringstream out;
        out << runtimeSource();
        for (const auto &function : functions)
            out << "static QVariant " << functionName(function.second) << "(SandEnv &, const QVariantList &);\n";
        out << '\n';
        for (const auto &function : functions)
            emitFunction(out, function.first, function.second);
        out << "int main(int argc, char **argv)\n{\n"
            << "    QApplication app(argc, argv);\n"
            << "    SandEnv env;\n"
            << "    env.setLocal(\"__args\", app.arguments().mid(1));\n";
        emitStatements(out, program, "env", 1, true);
        out <<"to_this:\n"<< (hasWidgets ? "    return app.exec();\n}\n" : "    return 0;\n}\n");
        return out.str();
    }

private:
    struct FunctionType
    {
        std::vector<std::string> parameters;
        std::string result;
    };
    std::vector<std::pair<ASTNode *, size_t>> functions;
    std::unordered_map<ASTNode *, size_t> functionIds;
    std::unordered_map<std::string, ASTNode *> widgetClasses;
    std::unordered_map<std::string, FunctionType> functionTypes;
    std::unordered_map<std::string, std::string> globalTypes;
    size_t nextTemporary = 0;

    static std::string declaredName(const ASTNode *node)
    {
        if (!node)
            return {};
        switch (node->kind)
        {
        case ASTNode::ASSIGN:
        case ASTNode::FUNC_DEF:
        case ASTNode::CLASS_DEF:
        case ASTNode::WIDGET_CLASS_DEF:
        case ASTNode::NAMESPACE_DEF:
            return node->val;
        case ASTNode::FORWARD_DECL:
            if (node->val.rfind("func:", 0) == 0)
                return node->val.substr(5);
            if (node->val.rfind("class:", 0) == 0)
                return node->val.substr(6);
            return {};
        default:
            return {};
        }
    }

    void expandImports(ASTNode *node, const std::filesystem::path &sourcePath,
                       const std::filesystem::path &executablePath,
                       std::vector<std::filesystem::path> importStack)
    {
        if (!node)
            return;
        std::vector<std::unique_ptr<ASTNode>> expanded;
        for (auto &child : node->children)
        {
            if (child->kind != ASTNode::IMPORT)
            {
                expandImports(child.get(), sourcePath, executablePath, importStack);
                expanded.push_back(std::move(child));
                continue;
            }

            const std::filesystem::path requested(child->val);
            std::vector<std::filesystem::path> candidates;
            if (requested.is_absolute())
                candidates.push_back(requested);
            else
            {
                if (!sourcePath.empty())
                    candidates.push_back(sourcePath.parent_path() / requested);
                if (!executablePath.empty())
                    candidates.push_back(executablePath.parent_path() / requested);
            }
            auto resolved = candidates.end();
            for (auto candidate = candidates.begin(); candidate != candidates.end(); ++candidate)
            {
                std::error_code error;
                if (std::filesystem::is_regular_file(*candidate, error))
                {
                    resolved = candidate;
                    break;
                }
            }
            if (resolved == candidates.end())
                throw std::runtime_error("line " + std::to_string(child->line) +
                                         ": cannot resolve imported module '" + child->val + "'");

            std::error_code pathError;
            const std::filesystem::path modulePath =
                std::filesystem::weakly_canonical(*resolved, pathError);
            const std::filesystem::path canonicalPath =
                pathError ? std::filesystem::absolute(*resolved).lexically_normal() : modulePath;
            if (std::find(importStack.begin(), importStack.end(), canonicalPath) != importStack.end())
                throw std::runtime_error("line " + std::to_string(child->line) +
                                         ": cyclic module import involving '" + child->val + "'");

            std::ifstream input(canonicalPath, std::ios::binary);
            if (!input)
                throw std::runtime_error("cannot open imported module '" + canonicalPath.string() + "'");
            std::ostringstream source;
            source << input.rdbuf();
            if (input.bad())
                throw std::runtime_error("failed while reading imported module '" + canonicalPath.string() + "'");
            const auto importedSource = preprocess_source(source.str(), canonicalPath);
            auto module = parse_source(importedSource);
            importStack.push_back(canonicalPath);
            expandImports(module.get(), canonicalPath, executablePath, std::move(importStack));

            std::unordered_set<std::string> selected;
            for (const auto &name : child->children)
                selected.insert(name->val);
            for (auto &statement : module->children)
            {
                const std::string name = declaredName(statement.get());
                if (child->val2 != "selective" || selected.count(name))
                    expanded.push_back(std::move(statement));
            }
        }
        node->children = std::move(expanded);
    }

    static std::string functionName(size_t id)
    {
        return "sand_function_" + std::to_string(id);
    }

    [[noreturn]] static void unsupported(const ASTNode *node, const std::string &feature)
    {
        throw std::runtime_error("line " + std::to_string(node ? node->line : 0) +
                                 ": native Qt C++ translation does not support " + feature);
    }

    void collectFunctions(ASTNode *node)
    {
        if (!node)
            return;
        if (node->kind == ASTNode::FUNC_DEF)
        {
            const size_t id = functions.size();
            functions.emplace_back(node, id);
            functionIds.emplace(node, id);
        }
        else if (node->kind == ASTNode::WIDGET_CLASS_DEF)
        {
            widgetClasses[node->val] = node;
        }
        for (auto &child : node->children)
            collectFunctions(child.get());
    }

    static void validateTypeName(const std::string &type, const ASTNode *node)
    {
        if (type != "number" && type != "string" && type != "regex" &&
            type != "unit" && type != "dyna")
            throw std::runtime_error("line " + std::to_string(node ? node->line : 0) +
                                     ": unknown type '" + type + "'");
    }

    static std::string inferredType(
        ASTNode *node, const std::unordered_map<std::string, std::string> &variables,
        const std::unordered_map<std::string, FunctionType> &functionTypes)
    {
        if (!node)
            return {};
        switch (node->kind)
        {
        case ASTNode::LIT_NUM:
            return "number";
        case ASTNode::LIT_STR:
            return "string";
        case ASTNode::LIT_REGEX:
            return "regex";
        case ASTNode::LIT_NULL:
            return "unit";
        case ASTNode::VAR:
        {
            const auto found = variables.find(node->val);
            return found == variables.end() || found->second == "dyna" ? "" : found->second;
        }
        case ASTNode::BINARY:
            if (node->val == "->")
                return "number";
            if (node->val == "==" || node->val == "!=" || node->val == "<" ||
                node->val == ">" || node->val == "<=" || node->val == ">=" ||
                node->val == "&&" || node->val == "and" || node->val == "||" ||
                node->val == "or")
                return "number";
            {
                const std::string left =
                    inferredType(node->children[0].get(), variables, functionTypes);
                const std::string right =
                    inferredType(node->children[1].get(), variables, functionTypes);
                if (left.empty() || right.empty())
                    return {};
                if (node->val == "+" && left == "string" && right == "string")
                    return "string";
                if ((node->val == "+" || node->val == "-" || node->val == "*" ||
                     node->val == "/" || node->val == "^") &&
                    left == "number" && right == "number")
                    return "number";
                return {};
            }
        case ASTNode::UNARY:
            if (node->val == "!" || node->val == "not")
                return "number";
            return inferredType(node->children[0].get(), variables, functionTypes);
        case ASTNode::CALL:
        {
            const auto function = functionTypes.find(node->val);
            if (function != functionTypes.end())
                return function->second.result;
            if (node->val == "input" || node->val == "string" || node->val == "conc")
                return "string";
            if (node->val == "output" || node->val == "outputLine" || node->val == "sleep")
                return "unit";
            if (node->val == "number" || node->val == "len" || node->val == "sqrt" ||
                node->val == "cbrt" || node->val == "abs" || node->val == "pow" ||
                node->val == "pi" || node->val == "time" || node->val == "time_ms")
                return "number";
            break;
        }
        default:
            break;
        }
        return {};
    }

    void validateExpression(ASTNode *node,
                            const std::unordered_map<std::string, std::string> &variables)
    {
        if (!node)
            return;
        if (node->kind == ASTNode::BINARY && node->val == "->")
        {
            const std::string left = inferredType(node->children[0].get(), variables, functionTypes);
            const std::string right = inferredType(node->children[1].get(), variables, functionTypes);
            if ((!left.empty() && left != "string") || (!right.empty() && right != "regex"))
                throw std::runtime_error("line " + std::to_string(node->line) +
                                         ": regex matching requires string -> regex");
        }
        if (node->kind == ASTNode::BINARY &&
            (node->val == "+" || node->val == "-" || node->val == "*" ||
             node->val == "/" || node->val == "^"))
        {
            const std::string left = inferredType(node->children[0].get(), variables, functionTypes);
            const std::string right = inferredType(node->children[1].get(), variables, functionTypes);
            if (!left.empty() && !right.empty() &&
                !((node->val == "+" && left == "string" && right == "string") ||
                  (left == "number" && right == "number")))
                throw std::runtime_error("line " + std::to_string(node->line) +
                                         ": operator '" + node->val +
                                         "' does not support " + left + " and " + right);
        }
        if (node->kind == ASTNode::UNARY && node->val == "-")
        {
            const std::string operand =
                inferredType(node->children[0].get(), variables, functionTypes);
            if (!operand.empty() && operand != "number")
                throw std::runtime_error("line " + std::to_string(node->line) +
                                         ": unary '-' requires a number");
        }
        if (node->kind == ASTNode::CALL)
        {
            const auto function = functionTypes.find(node->val);
            if (function != functionTypes.end())
            {
                for (size_t i = 0;
                     i < node->children.size() && i < function->second.parameters.size(); ++i)
                {
                    const std::string &expected = function->second.parameters[i];
                    const std::string actual =
                        inferredType(node->children[i].get(), variables, functionTypes);
                    if (!expected.empty() && expected != "dyna" && !actual.empty() &&
                        actual != expected)
                        throw std::runtime_error("line " + std::to_string(node->line) +
                                                 ": argument " + std::to_string(i + 1) +
                                                 " of '" + node->val + "' must be " + expected);
                }
            }
        }
        for (auto &child : node->children)
            validateExpression(child.get(), variables);
    }

    void validateStatements(
        ASTNode *block, std::unordered_map<std::string, std::string> &variables,
        const std::string &returnType = {})
    {
        if (!block)
            return;
        for (auto &statement : block->children)
        {
            ASTNode *node = statement.get();
            if (node->kind == ASTNode::ASSIGN && node->val != "_expr")
            {
                validateExpression(node->children[0].get(), variables);
                const std::string expected = node->val2.empty()
                    ? (variables.count(node->val) ? variables.at(node->val) : "")
                    : node->val2;
                if (!node->val2.empty())
                    validateTypeName(node->val2, node);
                const std::string actual =
                    inferredType(node->children[0].get(), variables, functionTypes);
                if (!expected.empty() && expected != "dyna" && !actual.empty() &&
                    expected != actual)
                    throw std::runtime_error("line " + std::to_string(node->line) +
                                             ": variable '" + node->val + "' is " +
                                             expected + " but assigned " + actual);
                if (!node->val2.empty())
                    variables[node->val] = node->val2;
            }
            else if (node->kind == ASTNode::RETURN && !returnType.empty())
            {
                validateExpression(node->children.empty() ? nullptr : node->children[0].get(),
                                   variables);
                const std::string actual = inferredType(
                    node->children.empty() ? nullptr : node->children[0].get(),
                    variables, functionTypes);
                if (!actual.empty() && returnType != "dyna" && returnType != actual)
                    throw std::runtime_error("line " + std::to_string(node->line) +
                                             ": function returns " + actual +
                                             " but declares " + returnType);
            }
            else
            {
                validateExpression(node, variables);
            }
            if (node->kind == ASTNode::IF || node->kind == ASTNode::WHILE ||
                node->kind == ASTNode::FOR_IN)
            {
                for (size_t i = 1; i < node->children.size(); ++i)
                {
                    auto nestedTypes = variables;
                    validateStatements(node->children[i].get(), nestedTypes, returnType);
                }
            }
            else if (node->kind == ASTNode::SWITCH)
            {
                for (size_t i = 1; i < node->children.size(); ++i)
                {
                    auto nestedTypes = variables;
                    validateStatements(node->children[i]->children.back().get(),
                                       nestedTypes, returnType);
                }
            }
        }
    }

    void validateTypes(ASTNode *program)
    {
        for (const auto &function : functions)
        {
            ASTNode *node = function.first;
            FunctionType signature;
            signature.result = node->val2.rfind("worker:", 0) == 0
                ? node->val2.substr(7)
                : (node->val2 == "worker" ? "" : node->val2);
            if (!signature.result.empty())
                validateTypeName(signature.result, node);
            for (size_t i = 0; i + 1 < node->children.size(); ++i)
            {
                ASTNode *param = node->children[i].get();
                if (!param->val2.empty())
                    validateTypeName(param->val2, param);
                signature.parameters.push_back(param->val2);
            }
            functionTypes[node->val] = std::move(signature);
        }

        for (const auto &statement : program->children)
        {
            ASTNode *node = statement.get();
            if (node->kind == ASTNode::ASSIGN && node->val != "_expr" &&
                !node->val2.empty())
            {
                validateTypeName(node->val2, node);
                globalTypes[node->val] = node->val2;
            }
        }
        for (const auto &function : functions)
        {
            ASTNode *node = function.first;
            auto variables = globalTypes;
            for (size_t i = 0; i + 1 < node->children.size(); ++i)
            {
                ASTNode *param = node->children[i].get();
                if (param->children.empty())
                    continue;
                variables[param->children[0]->val] = param->val2;
                if (param->children.size() > 1)
                {
                    validateExpression(param->children[1].get(), variables);
                    const std::string actual = inferredType(
                        param->children[1].get(), variables, functionTypes);
                    if (!param->val2.empty() && param->val2 != "dyna" &&
                        !actual.empty() && actual != param->val2)
                        throw std::runtime_error("line " + std::to_string(param->line) +
                                                 ": default value for parameter '" +
                                                 param->children[0]->val + "' must be " +
                                                 param->val2);
                }
            }
        }
        auto globals = globalTypes;
        validateStatements(program, globals);
        for (const auto &function : functions)
        {
            ASTNode *node = function.first;
            auto variables = globalTypes;
            for (size_t i = 0; i + 1 < node->children.size(); ++i)
            {
                ASTNode *param = node->children[i].get();
                if (!param->children.empty())
                    variables[param->children[0]->val] = param->val2;
            }
            const auto signature = functionTypes.at(node->val);
            validateStatements(node->children.back().get(), variables, signature.result);
        }
    }

    static bool containsWidgets(const ASTNode *node)
    {
        if (!node)
            return false;
        if (node->kind == ASTNode::WIDGET_DECL ||
            node->kind == ASTNode::WIDGET_CLASS_DEF ||
            node->kind == ASTNode::SLOT_CONNECT_EXPR ||
            node->kind == ASTNode::SLOT_DISCONNECT_EXPR ||
            node->kind == ASTNode::EMIT_EXPR)
            return true;
        for (const auto &child : node->children)
        {
            if (containsWidgets(child.get()))
                return true;
        }
        return false;
    }

    static std::string runtimeSource()
    {
        return R"CPP(        #include <QApplication>
        #include <QAbstractButton>
        #include <QCheckBox>
        #include <QComboBox>
#include <QDateTime>
        #include <QDateEdit>
        #include <QDateTimeEdit>
        #include <QDoubleSpinBox>
        #include <QGroupBox>
        #include <QHash>
        #include <QLabel>
        #include <QLCDNumber>
        #include <QLineEdit>
        #include <QLayout>
        #include <QMainWindow>
#include <QMap>
        #include <QPointer>
        #include <QProgressBar>
        #include <QPushButton>
        #include <QRadioButton>
        #include <QScrollBar>
        #include <QSet>
        #include <QSlider>
        #include <QSpinBox>
#include <QStringList>
        #include <QTabWidget>
        #include <QTableView>
        #include <QTableWidget>
        #include <QTextBrowser>
        #include <QTextEdit>
#include <QTextStream>
        #include <QToolBox>
        #include <QToolBar>
        #include <QToolButton>
        #include <QTreeView>
        #include <QTreeWidget>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QThread>
        #include <QWidget>
        #include <QRegularExpression>
#include <cmath>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

static int BD_DIV_PRECISION = 50;

struct BigDecimal
{
    std::string integer = "0";
    std::string fractional;
    bool negative = false;

    BigDecimal() = default;
    explicit BigDecimal(const std::string &text)
    {
        if (text.empty())
            throw std::runtime_error("BigDecimal parse: empty string");
        size_t start = 0;
        if (text[0] == '-')
        {
            negative = true;
            start = 1;
        }
        const size_t dot = text.find('.', start);
        integer = dot == std::string::npos ? text.substr(start) : text.substr(start, dot - start);
        fractional = dot == std::string::npos ? std::string() : text.substr(dot + 1);
        normalize();
    }
    BigDecimal(long long value)
    {
        if (value < 0)
        {
            negative = true;
            value = -value;
        }
        integer = std::to_string(value);
        normalize();
    }
    void normalize()
    {
        size_t first = 0;
        while (first + 1 < integer.size() && integer[first] == '0')
            ++first;
        integer = integer.substr(first);
        while (!fractional.empty() && fractional.back() == '0')
            fractional.pop_back();
        if (integer.empty() || integer == "0")
        {
            integer = "0";
            if (fractional.empty())
                negative = false;
        }
    }
    int compareMagnitude(const BigDecimal &other) const
    {
        if (integer.size() != other.integer.size())
            return integer.size() > other.integer.size() ? 1 : -1;
        const int integerResult = integer.compare(other.integer);
        if (integerResult != 0)
            return integerResult;
        const size_t digits = std::max(fractional.size(), other.fractional.size());
        for (size_t i = 0; i < digits; ++i)
        {
            const char lhs = i < fractional.size() ? fractional[i] : '0';
            const char rhs = i < other.fractional.size() ? other.fractional[i] : '0';
            if (lhs != rhs)
                return lhs - rhs;
        }
        return 0;
    }
    int compare(const BigDecimal &other) const
    {
        if (negative != other.negative)
            return negative ? -1 : 1;
        const int magnitude = compareMagnitude(other);
        return negative ? -magnitude : magnitude;
    }
    BigDecimal operator+(const BigDecimal &other) const
    {
        auto addRaw = [](const std::string &a, const std::string &b)
        {
            std::string result;
            int carry = 0;
            int i = static_cast<int>(a.size()) - 1;
            int j = static_cast<int>(b.size()) - 1;
            while (i >= 0 || j >= 0 || carry)
            {
                const int sum = (i >= 0 ? a[i--] - '0' : 0) +
                                (j >= 0 ? b[j--] - '0' : 0) + carry;
                result.push_back(static_cast<char>('0' + sum % 10));
                carry = sum / 10;
            }
            std::reverse(result.begin(), result.end());
            return result;
        };
        auto subtractRaw = [](const std::string &a, const std::string &b)
        {
            std::string result;
            int borrow = 0;
            int i = static_cast<int>(a.size()) - 1;
            int j = static_cast<int>(b.size()) - 1;
            while (i >= 0)
            {
                int digit = a[i--] - '0' - borrow;
                const int rhs = j >= 0 ? b[j--] - '0' : 0;
                borrow = digit < rhs ? 1 : 0;
                if (borrow)
                    digit += 10;
                result.push_back(static_cast<char>('0' + digit - rhs));
            }
            std::reverse(result.begin(), result.end());
            const size_t first = result.find_first_not_of('0');
            return first == std::string::npos ? std::string("0") : result.substr(first);
        };
        BigDecimal result;
        const size_t scale = std::max(fractional.size(), other.fractional.size());
        std::string lhsFraction = fractional;
        std::string rhsFraction = other.fractional;
        lhsFraction.resize(scale, '0');
        rhsFraction.resize(scale, '0');
        if (negative == other.negative)
        {
            result.negative = negative;
            std::string fraction = addRaw(lhsFraction, rhsFraction);
            std::string whole = addRaw(integer, other.integer);
            if (fraction.size() > scale)
            {
                whole = addRaw(whole, "1");
                fraction.erase(0, 1);
            }
            result.integer = std::move(whole);
            result.fractional = std::move(fraction);
        }
        else
        {
            const int order = compareMagnitude(other);
            const std::string &largerInteger = order >= 0 ? integer : other.integer;
            const std::string &smallerInteger = order >= 0 ? other.integer : integer;
            const std::string &largerFraction = order >= 0 ? lhsFraction : rhsFraction;
            const std::string &smallerFraction = order >= 0 ? rhsFraction : lhsFraction;
            result.negative = order >= 0 ? negative : other.negative;
            if (largerFraction < smallerFraction)
            {
                result.integer = subtractRaw(subtractRaw(largerInteger, smallerInteger), "1");
                std::string nine(scale, '9');
                result.fractional = subtractRaw(
                    addRaw(addRaw(nine, largerFraction), "1"), smallerFraction);
            }
            else
            {
                result.integer = subtractRaw(largerInteger, smallerInteger);
                result.fractional = subtractRaw(largerFraction, smallerFraction);
            }
        }
        if (result.fractional.size() < scale)
            result.fractional.insert(0, scale - result.fractional.size(), '0');
        result.normalize();
        return result;
    }
    BigDecimal operator-(const BigDecimal &other) const
    {
        BigDecimal opposite = other;
        opposite.negative = !opposite.negative;
        return *this + opposite;
    }
    BigDecimal operator*(const BigDecimal &other) const
    {
        const std::string lhs = integer + fractional;
        const std::string rhs = other.integer + other.fractional;
        std::vector<int> digits(lhs.size() + rhs.size(), 0);
        for (int i = static_cast<int>(lhs.size()) - 1; i >= 0; --i)
            for (int j = static_cast<int>(rhs.size()) - 1; j >= 0; --j)
            {
                const int product = (lhs[i] - '0') * (rhs[j] - '0');
                const int sum = digits[i + j + 1] + product;
                digits[i + j + 1] = sum % 10;
                digits[i + j] += sum / 10;
            }
        std::string full;
        bool leading = true;
        for (int digit : digits)
        {
            if (digit)
                leading = false;
            if (!leading)
                full.push_back(static_cast<char>('0' + digit));
        }
        if (full.empty())
            full = "0";
        const int scale = static_cast<int>(fractional.size() + other.fractional.size());
        const int split = static_cast<int>(full.size()) - scale;
        BigDecimal result;
        result.negative = negative != other.negative;
        if (split <= 0)
        {
            result.integer = "0";
            result.fractional = std::string(static_cast<size_t>(-split), '0') + full;
        }
        else
        {
            result.integer = full.substr(0, static_cast<size_t>(split));
            result.fractional = full.substr(static_cast<size_t>(split));
        }
        result.normalize();
        return result;
    }
    BigDecimal operator/(const BigDecimal &other) const
    {
        if (other.compare(BigDecimal("0")) == 0)
            throw std::runtime_error("division by zero");
        const bool resultNegative = negative != other.negative;
        auto normalizeRaw = [](std::string value)
        {
            const size_t first = value.find_first_not_of('0');
            return first == std::string::npos ? std::string("0") : value.substr(first);
        };
        const std::string numerator = normalizeRaw(integer + fractional);
        const std::string denominator = normalizeRaw(other.integer + other.fractional);
        const int numeratorShift = BD_DIV_PRECISION + static_cast<int>(other.fractional.size()) -
                                   static_cast<int>(fractional.size());
        std::string scaledNumerator = numerator;
        std::string scaledDenominator = denominator;
        if (numeratorShift >= 0)
            scaledNumerator += std::string(static_cast<size_t>(numeratorShift), '0');
        else
            scaledDenominator += std::string(static_cast<size_t>(-numeratorShift), '0');
        std::string quotient;
        std::string remainder = "0";
        auto compareRaw = [](const std::string &a, const std::string &b)
        {
            if (a.size() != b.size())
                return a.size() > b.size() ? 1 : -1;
            return a.compare(b);
        };
        auto subtractRaw = [](const std::string &a, const std::string &b)
        {
            std::string result;
            int borrow = 0;
            int i = static_cast<int>(a.size()) - 1;
            int j = static_cast<int>(b.size()) - 1;
            while (i >= 0)
            {
                int digit = a[i--] - '0' - borrow;
                const int rhs = j >= 0 ? b[j--] - '0' : 0;
                borrow = digit < rhs ? 1 : 0;
                if (borrow)
                    digit += 10;
                result.push_back(static_cast<char>('0' + digit - rhs));
            }
            std::reverse(result.begin(), result.end());
            const size_t first = result.find_first_not_of('0');
            return first == std::string::npos ? std::string("0") : result.substr(first);
        };
        for (char digit : scaledNumerator)
        {
            if (remainder == "0")
                remainder.clear();
            remainder.push_back(digit);
            const size_t first = remainder.find_first_not_of('0');
            if (first == std::string::npos)
                remainder = "0";
            else if (first)
                remainder.erase(0, first);
            int quotientDigit = 0;
            while (compareRaw(remainder, scaledDenominator) >= 0)
            {
                remainder = subtractRaw(remainder, scaledDenominator);
                ++quotientDigit;
            }
            quotient.push_back(static_cast<char>('0' + quotientDigit));
        }
        const size_t first = quotient.find_first_not_of('0');
        if (first == std::string::npos)
            quotient = "0";
        else if (first)
            quotient.erase(0, first);
        BigDecimal result;
        result.negative = resultNegative;
        const int dot = static_cast<int>(quotient.size()) - BD_DIV_PRECISION;
        if (dot <= 0)
        {
            result.integer = "0";
            result.fractional = std::string(static_cast<size_t>(-dot), '0') + quotient;
        }
        else
        {
            result.integer = quotient.substr(0, static_cast<size_t>(dot));
            result.fractional = quotient.substr(static_cast<size_t>(dot));
        }
        result.normalize();
        return result;
    }
    std::string to_string() const
    {
        return (negative && (integer != "0" || !fractional.empty()) ? "-" : "") +
               integer + (fractional.empty() ? "" : "." + fractional);
    }
};
Q_DECLARE_METATYPE(BigDecimal)

static QString sand_string(const QVariant &value);
static QVariant sand_decimal(const BigDecimal &value);

static BigDecimal sand_abs_decimal(BigDecimal value)
{
    value.negative = false;
    return value;
}

static BigDecimal sand_sqrt_decimal(const BigDecimal &value)
{
    if (value.negative)
        throw std::runtime_error("sqrt() expects a non-negative number");
    if (value.compare(BigDecimal("0")) == 0)
        return BigDecimal("0");
    const BigDecimal epsilon("0.000000000000000000000000000000000000000000000001");
    BigDecimal estimate = value.compare(BigDecimal("1")) > 0 ? value : BigDecimal("1");
    for (int i = 0; i < 256; ++i)
    {
        const BigDecimal next = (estimate + value / estimate) / BigDecimal("2");
        if (sand_abs_decimal(next - estimate).compare(epsilon) <= 0)
            return next;
        estimate = next;
    }
    return estimate;
}

static BigDecimal sand_cbrt_decimal(const BigDecimal &value)
{
    if (value.compare(BigDecimal("0")) == 0)
        return BigDecimal("0");
    const bool negative = value.negative;
    const BigDecimal magnitude = sand_abs_decimal(value);
    BigDecimal estimate = magnitude.compare(BigDecimal("1")) > 0
        ? magnitude : BigDecimal("1");
    const BigDecimal epsilon("0.000000000000000000000000000000000000000000000001");
    for (int i = 0; i < 256; ++i)
    {
        const BigDecimal next = (estimate * BigDecimal("2") +
                                 magnitude / (estimate * estimate)) / BigDecimal("3");
        if (sand_abs_decimal(next - estimate).compare(epsilon) <= 0)
        {
            BigDecimal result = next;
            result.negative = negative;
            return result;
        }
        estimate = next;
    }
    estimate.negative = negative;
    return estimate;
}

static BigDecimal sand_ln_decimal(const BigDecimal &value)
{
    if (value.negative || value.compare(BigDecimal("0")) == 0)
        throw std::runtime_error("fractional powers require a positive base");
    BigDecimal normalized = value;
    int scale = 0;
    while (normalized.compare(BigDecimal("1.5")) > 0 && scale < 4096)
    {
        normalized = normalized / BigDecimal("2");
        ++scale;
    }
    while (normalized.compare(BigDecimal("0.75")) < 0 && scale > -4096)
    {
        normalized = normalized * BigDecimal("2");
        --scale;
    }
    if (scale == 4096 || scale == -4096)
        throw std::runtime_error("power operand is outside supported range");
    const BigDecimal z = (normalized - BigDecimal("1")) / (normalized + BigDecimal("1"));
    const BigDecimal zSquared = z * z;
    BigDecimal term = z;
    BigDecimal sum = z;
    const BigDecimal epsilon("0.000000000000000000000000000000000000000000000001");
    for (long long denominator = 3; denominator < 10001; denominator += 2)
    {
        term = term * zSquared;
        const BigDecimal addend = term / BigDecimal(denominator);
        sum = sum + addend;
        if (sand_abs_decimal(addend).compare(epsilon) <= 0)
            break;
    }
    static const BigDecimal ln2(
        "0.69314718055994530941723212145817656807550013436026");
    return sum * BigDecimal("2") + ln2 * BigDecimal(static_cast<long long>(scale));
}

static BigDecimal sand_exp_decimal(const BigDecimal &value)
{
    BigDecimal reduced = value;
    int squarings = 0;
    while (sand_abs_decimal(reduced).compare(BigDecimal("1")) > 0 && squarings < 4096)
    {
        reduced = reduced / BigDecimal("2");
        ++squarings;
    }
    if (squarings == 4096)
        throw std::runtime_error("power exponent is outside supported range");
    BigDecimal sum("1");
    BigDecimal term("1");
    const BigDecimal epsilon("0.000000000000000000000000000000000000000000000001");
    for (long long i = 1; i < 10001; ++i)
    {
        term = (term * reduced) / BigDecimal(i);
        sum = sum + term;
        if (sand_abs_decimal(term).compare(epsilon) <= 0)
            break;
    }
    for (int i = 0; i < squarings; ++i)
        sum = sum * sum;
    return sum;
}

static BigDecimal sand_power_decimal(const BigDecimal &base, const BigDecimal &exponent)
{
    if (exponent.fractional.empty())
    {
        const std::string magnitude = exponent.integer;
        if (magnitude.size() > 6)
            throw std::runtime_error("integer exponent is too large");
        unsigned long long remaining = std::stoull(magnitude);
        if (remaining > 1000000)
            throw std::runtime_error("integer exponent is too large");
        BigDecimal factor = base;
        BigDecimal result("1");
        while (remaining)
        {
            if (remaining & 1)
                result = result * factor;
            remaining >>= 1;
            if (remaining)
                factor = factor * factor;
        }
        if (exponent.negative)
            return BigDecimal("1") / result;
        return result;
    }
    if (base.negative)
        throw std::runtime_error("fractional power of a negative number is not real");
    if (base.compare(BigDecimal("0")) == 0)
    {
        if (exponent.negative)
            throw std::runtime_error("zero cannot be raised to a negative power");
        return BigDecimal("0");
    }
    return sand_exp_decimal(exponent * sand_ln_decimal(base));
}

static QVariant sand_regex_match(const QVariant &text, const QVariant &pattern)
{
    const QRegularExpression regex(sand_string(pattern));
    if (!regex.isValid())
        throw std::runtime_error(("invalid regex: " + regex.errorString()).toStdString());
    return sand_decimal(BigDecimal(regex.match(sand_string(text)).hasMatch() ? 1 : 0));
}

struct SandDependencyObserver
{
    std::function<void()> update;
};

struct SandEnv
{
    struct Frame
    {
        QMap<QString, QVariant> values;
        QMap<QString, QVector<std::weak_ptr<SandDependencyObserver>>> observers;
        std::shared_ptr<Frame> parent;
        explicit Frame(std::shared_ptr<Frame> p = {}) : parent(std::move(p)) {}
    };
    using Dependency = std::pair<std::weak_ptr<Frame>, QString>;
    static thread_local QVector<Dependency> *activeDependencies;
    std::shared_ptr<Frame> frame;

    SandEnv() : frame(std::make_shared<Frame>()) {}
    explicit SandEnv(SandEnv *p)
        : frame(std::make_shared<Frame>(p ? p->frame : std::shared_ptr<Frame>{})) {}
    static void recordDependency(const std::shared_ptr<Frame> &source, const QString &name)
    {
        if (!activeDependencies)
            return;
        for (const Dependency &dependency : *activeDependencies)
        {
            if (dependency.first.lock() == source && dependency.second == name)
                return;
        }
        activeDependencies->push_back({source, name});
    }
    static void notifyDependents(const std::shared_ptr<Frame> &source, const QString &name)
    {
        auto found = source->observers.find(name);
        if (found == source->observers.end())
            return;
        QVector<std::shared_ptr<SandDependencyObserver>> active;
        QVector<std::weak_ptr<SandDependencyObserver>> remaining;
        for (const auto &observer : found.value())
        {
            if (auto current = observer.lock())
            {
                active.push_back(current);
                remaining.push_back(current);
            }
        }
        found.value() = std::move(remaining);
        for (const auto &observer : active)
            observer->update();
    }
    bool contains(const QString &name) const
    {
        return frame->values.contains(name) || (frame->parent && SandEnv(frame->parent).contains(name));
    }
    QVariant get(const QString &name) const
    {
        for (auto current = frame; current; current = current->parent)
        {
            const auto value = current->values.constFind(name);
            if (value != current->values.cend())
            {
                recordDependency(current, name);
                return value.value();
            }
        }
        recordDependency(frame, name);
        return {};
    }
    explicit SandEnv(std::shared_ptr<Frame> f) : frame(std::move(f)) {}
    void setLocal(const QString &name, const QVariant &value)
    {
        frame->values.insert(name, value);
        notifyDependents(frame, name);
    }
    void setGlobal(const QString &name, const QVariant &value)
    {
        std::shared_ptr<Frame> root = frame;
        while (root->parent)
            root = root->parent;
        root->values.insert(name, value);
        notifyDependents(root, name);
    }
    void set(const QString &name, const QVariant &value)
    {
        auto target = frame;
        while (target && !target->values.contains(name))
            target = target->parent;
        if (!target)
            target = frame;
        target->values.insert(name, value);
        notifyDependents(target, name);
    }
};
thread_local QVector<SandEnv::Dependency> *SandEnv::activeDependencies = nullptr;

struct SandDependencyCapture
{
    QVector<SandEnv::Dependency> dependencies;
    QVector<SandEnv::Dependency> *previous = SandEnv::activeDependencies;
    SandDependencyCapture() { SandEnv::activeDependencies = &dependencies; }
    ~SandDependencyCapture() { SandEnv::activeDependencies = previous; }
};

struct SandCallable
{
    std::function<QVariant(SandEnv &, const QVariantList &)> call;
    std::shared_ptr<int> identity = std::make_shared<int>(0);
};
Q_DECLARE_METATYPE(SandCallable)

struct SandClass;
struct SandClassValue
{
    std::shared_ptr<SandClass> value;
    bool operator==(const SandClassValue &other) const { return value == other.value; }
};
struct SandNamespaceValue
{
    std::shared_ptr<SandEnv::Frame> frame;
    bool operator==(const SandNamespaceValue &other) const { return frame == other.frame; }
};
struct SandClass
{
    QString name;
    std::shared_ptr<SandClass> parent;
    QMap<QString, SandCallable> instanceMethods;
    QMap<QString, SandCallable> staticMethods;
};
struct SandObject
{
    std::shared_ptr<SandClass> type;
    QMap<QString, QVariant> members;
};
struct SandObjectValue
{
    std::shared_ptr<SandObject> value;
    bool operator==(const SandObjectValue &other) const { return value == other.value; }
};
struct SandWidgetRef
{
    QPointer<QWidget> value;
    bool operator==(const SandWidgetRef &other) const { return value == other.value; }
};
Q_DECLARE_METATYPE(SandClassValue)
Q_DECLARE_METATYPE(SandObjectValue)
Q_DECLARE_METATYPE(SandNamespaceValue)
Q_DECLARE_METATYPE(SandWidgetRef)
static QWidget *sand_widget_from_value(const QVariant &value);
static QVariant sand_get_widget_property(QWidget *widget, const QString &name);
static QVariant sand_widget_call(QWidget *widget, const QString &name, const QVariantList &args);
struct SandWidgetSlot
{
    SandCallable callable;
    SandEnv context;
    QMetaObject::Connection connection;
};

static QString sand_string(const QVariant &value)
{
    if (!value.isValid() || value.isNull())
        return QStringLiteral("null");
    if (value.metaType().id() == qMetaTypeId<BigDecimal>())
        return QString::fromStdString(value.value<BigDecimal>().to_string());
    if (value.metaType().id() == QMetaType::QString)
        return value.toString();
    if (value.metaType().id() == QMetaType::QVariantList)
    {
        QStringList parts;
        for (const QVariant &item : value.toList())
            parts.push_back(sand_string(item));
        return "[" + parts.join(", ") + "]";
    }
    if (value.metaType().id() == QMetaType::QVariantMap)
    {
        QStringList parts;
        const QVariantMap map = value.toMap();
        for (auto it = map.cbegin(); it != map.cend(); ++it)
            parts.push_back(it.key() + ": " + sand_string(it.value()));
        return "{" + parts.join(", ") + "}";
    }
    return value.toString();
}

static BigDecimal sand_number(const QVariant &value)
{
    if (value.metaType().id() == qMetaTypeId<BigDecimal>())
        return value.value<BigDecimal>();
    if (value.metaType().id() == QMetaType::QString)
        return BigDecimal(value.toString().toStdString());
    bool ok = false;
    const QString text = value.toString();
    text.toLongLong(&ok);
    if (!ok)
    {
        text.toDouble(&ok);
        if (!ok)
            throw std::runtime_error("expected a number");
    }
    return BigDecimal(text.toStdString());
}

static BigDecimal sand_numeric_value(const QVariant &value)
{
    if (value.metaType().id() == qMetaTypeId<BigDecimal>())
        return value.value<BigDecimal>();
    if (value.metaType().id() == QMetaType::QString || !value.isValid())
        throw std::runtime_error("expected a number");
    bool ok = false;
    const QString text = value.toString();
    text.toLongLong(&ok);
    if (!ok)
    {
        text.toDouble(&ok);
        if (!ok)
            throw std::runtime_error("expected a number");
    }
    return BigDecimal(text.toStdString());
}

static QVariant sand_decimal(const BigDecimal &value) { return QVariant::fromValue(value); }
static bool sand_truth(const QVariant &value)
{
    return sand_numeric_value(value).compare(BigDecimal("0")) != 0;
}
static QVariant sand_from_double(double value)
{
    std::ostringstream text;
    text << std::setprecision(17) << value;
    return sand_decimal(BigDecimal(text.str()));
}
static QVariant sand_add(const QVariant &left, const QVariant &right)
{
    if (left.metaType().id() == QMetaType::QString &&
        right.metaType().id() == QMetaType::QString)
        return left.toString() + right.toString();
    return sand_decimal(sand_numeric_value(left) + sand_numeric_value(right));
}
static QVariant sand_compound(const QVariant &left, const QString &op, const QVariant &right)
{
    const BigDecimal lhs = sand_numeric_value(left);
    const BigDecimal rhs = sand_numeric_value(right);
    if (op == "+") return sand_decimal(lhs + rhs);
    if (op == "-") return sand_decimal(lhs - rhs);
    if (op == "*") return sand_decimal(lhs * rhs);
    if (op == "/") return sand_decimal(lhs / rhs);
    throw std::runtime_error("unknown compound assignment operator");
}
static int sand_compare(const QVariant &left, const QVariant &right)
{
    if (left.metaType().id() == QMetaType::QString &&
        right.metaType().id() == QMetaType::QString)
        return QString::compare(left.toString(), right.toString());
    return sand_numeric_value(left).compare(sand_numeric_value(right));
}
static bool sand_equal(const QVariant &left, const QVariant &right)
{
    if (left.metaType().id() == QMetaType::QString ||
        right.metaType().id() == QMetaType::QString)
        return left.metaType().id() == QMetaType::QString &&
               right.metaType().id() == QMetaType::QString &&
               left.toString() == right.toString();
    if (left.metaType().id() == qMetaTypeId<BigDecimal>() ||
        right.metaType().id() == qMetaTypeId<BigDecimal>() ||
        left.canConvert<qlonglong>() || right.canConvert<qlonglong>())
    {
        try { return sand_compare(left, right) == 0; }
        catch (const std::runtime_error &) { return false; }
    }
    return left == right;
}
static int sand_index_number(const QVariant &value)
{
    const BigDecimal number = sand_numeric_value(value);
    if (number.negative || !number.fractional.empty())
        throw std::runtime_error("index must be a non-negative integer");
    try
    {
        const unsigned long long parsed = std::stoull(number.integer);
        if (parsed > static_cast<unsigned long long>(std::numeric_limits<int>::max()))
            throw std::runtime_error("index is too large");
        return static_cast<int>(parsed);
    }
    catch (const std::out_of_range &)
    {
        throw std::runtime_error("index is too large");
    }
}
static QVariant sand_index(const QVariant &base, const QVariant &index)
{
    if (base.metaType().id() == QMetaType::QVariantList)
    {
        const QVariantList list = base.toList();
        const int i = sand_index_number(index);
        if (i < 0 || i >= list.size())
            throw std::runtime_error("array index out of range");
        return list.at(i);
    }
    if (base.metaType().id() == QMetaType::QVariantMap)
        return base.toMap().value(sand_string(index));
    if (base.metaType().id() == QMetaType::QString)
    {
        const QString text = base.toString();
        const int i = sand_index_number(index);
        if (i < 0 || i >= text.size())
            throw std::runtime_error("string index out of range");
        return text.mid(i, 1);
    }
    throw std::runtime_error("value is not indexable");
}
static QVariant sand_set_index(const QVariant &base, const QVariant &index, const QVariant &value)
{
    if (base.metaType().id() == QMetaType::QVariantList)
    {
        QVariantList list = base.toList();
        const int i = sand_index_number(index);
        if (i < 0 || i >= list.size())
            throw std::runtime_error("array index out of range");
        list[i] = value;
        return list;
    }
    if (base.metaType().id() == QMetaType::QVariantMap)
    {
        QVariantMap map = base.toMap();
        map.insert(sand_string(index), value);
        return map;
    }
    throw std::runtime_error("value is not index-assignable");
}
static QVariant sand_range(const QVariantList &args)
{
    const BigDecimal start = sand_numeric_value(args.at(0));
    const BigDecimal end = sand_numeric_value(args.at(1));
    const BigDecimal step = args.size() > 2 ? sand_numeric_value(args.at(2)) : BigDecimal("1");
    if (step.compare(BigDecimal("0")) == 0)
        throw std::runtime_error("range step cannot be zero");
    QVariantList values;
    for (BigDecimal value = start;
         step.negative ? value.compare(end) > 0 : value.compare(end) < 0;
         value = value + step)
    {
        if (values.size() >= 1000000)
            throw std::runtime_error("range exceeds one million items");
        values.push_back(sand_decimal(value));
    }
    return values;
}
static QVariantList sand_iterable(const QVariant &value)
{
    if (value.metaType().id() == QMetaType::QVariantList)
        return value.toList();
    throw std::runtime_error("for-in expects an array or range");
}
static QVariant sand_builtin(const QString &name, const QVariantList &args, SandEnv &env)
{
    if (name == "output" || name == "outputLine")
    {
        QTextStream out(stdout);
        for (const QVariant &arg : args)
            out << sand_string(arg);
        if (name == "outputLine")
            out << '\n';
        out.flush();
        return {};
    }
    if (name == "input")
        return QTextStream(stdin).readLine();
    if (name == "number")
    {
        if (args.size() != 1)
            throw std::runtime_error("number() expects one argument");
        return sand_decimal(sand_number(args.at(0)));
    }
    if (name == "string")
    {
        if (args.size() != 1)
            throw std::runtime_error("string() expects one argument");
        return sand_string(args.at(0));
    }
    if (name == "len")
    {
        if (args.size() != 1)
            throw std::runtime_error("len() expects one argument");
        if (args.at(0).metaType().id() == QMetaType::QVariantList)
            return args.at(0).toList().size();
        if (args.at(0).metaType().id() == QMetaType::QVariantMap)
            return args.at(0).toMap().size();
        return sand_string(args.at(0)).size();
    }
    if (name == "conc")
    {
        QString result;
        for (const QVariant &arg : args)
            result += sand_string(arg);
        return result;
    }
    if (name == "args")
        return env.get("__args");
    if (name == "pi")
        return sand_decimal(BigDecimal("3.14159265358979323846264338327950288419716939937510"));
    if (name == "time")
        return sand_decimal(BigDecimal(QDateTime::currentSecsSinceEpoch()));
    if (name == "time_ms")
        return sand_decimal(BigDecimal(QDateTime::currentMSecsSinceEpoch()));
    if (name == "sqrt" || name == "abs" || name == "cbrt")
    {
        if (args.size() != 1)
            throw std::runtime_error((name + "() expects one argument").toStdString());
        const BigDecimal argument = sand_numeric_value(args.at(0));
        if (name == "sqrt")
            return sand_decimal(sand_sqrt_decimal(argument));
        if (name == "abs")
            return sand_decimal(argument.negative ? BigDecimal("0") - argument : argument);
        return sand_decimal(sand_cbrt_decimal(argument));
    }
    if (name == "pow")
    {
        if (args.size() != 2)
            throw std::runtime_error("pow() expects two arguments");
        return sand_decimal(sand_power_decimal(
            sand_numeric_value(args.at(0)), sand_numeric_value(args.at(1))));
    }
    if (name == "sleep")
    {
        if (args.size() != 1)
            throw std::runtime_error("sleep() expects one argument");
        const BigDecimal milliseconds = sand_numeric_value(args.at(0));
        if (milliseconds.negative || !milliseconds.fractional.empty())
            throw std::runtime_error("sleep() expects a non-negative integer");
        QThread::msleep(static_cast<unsigned long>(std::stoull(milliseconds.integer)));
        return {};
    }
    throw std::runtime_error(("unknown function: " + name).toStdString());
}
static QVariant sand_call(const QVariant &callee, SandEnv &env, const QVariantList &args)
{
    if (!callee.isValid() || callee.metaType().id() != qMetaTypeId<SandCallable>())
        throw std::runtime_error("attempted to call a non-function");
    return callee.value<SandCallable>().call(env, args);
}
static QVariant sand_invoke(SandEnv &env, const QString &name, const QVariantList &args)
{
    if (env.contains(name))
        return sand_call(env.get(name), env, args);
    return sand_builtin(name, args, env);
}
struct SandMethod
{
    SandCallable callable;
    std::shared_ptr<SandClass> owner;
    bool found = false;
};
static SandMethod sand_find_method(std::shared_ptr<SandClass> type, const QString &name, bool isStatic)
{
    for (auto current = std::move(type); current; current = current->parent)
    {
        const auto &methods = isStatic ? current->staticMethods : current->instanceMethods;
        const auto method = methods.constFind(name);
        if (method != methods.cend())
            return {method.value(), current, true};
    }
    return {};
}
static QVariant sand_bind_method(const SandObjectValue &object, const SandMethod &method)
{
    return QVariant::fromValue(SandCallable{
        [object, method](SandEnv &caller, const QVariantList &args)
        {
            SandEnv methodEnv(&caller);
            methodEnv.setLocal("__super_class",
                QVariant::fromValue(SandClassValue{method.owner->parent}));
            QVariantList invocation{QVariant::fromValue(object)};
            invocation.append(args);
            return method.callable.call(methodEnv, invocation);
        }});
}
static QVariant sand_member(const QVariant &base, const QString &name)
{
    if (base.metaType().id() == QMetaType::QVariantMap)
        return base.toMap().value(name);
    if (QWidget *widget = sand_widget_from_value(base))
        return sand_get_widget_property(widget, name);
    if (base.metaType().id() == qMetaTypeId<SandNamespaceValue>())
    {
        const SandNamespaceValue ns = base.value<SandNamespaceValue>();
        const QVariant value = SandEnv(ns.frame).get(name);
        if (value.metaType().id() == qMetaTypeId<SandCallable>())
        {
            return QVariant::fromValue(SandCallable{
                [ns, value](SandEnv &, const QVariantList &args)
                {
                    SandEnv namespaceEnv(ns.frame);
                    return sand_call(value, namespaceEnv, args);
                }});
        }
        return value;
    }
    if (base.metaType().id() == qMetaTypeId<SandObjectValue>())
    {
        const SandObjectValue object = base.value<SandObjectValue>();
        if (!object.value)
            throw std::runtime_error("member access on an empty object");
        const auto member = object.value->members.constFind(name);
        if (member != object.value->members.cend())
            return member.value();
        const SandMethod method = sand_find_method(object.value->type, name, false);
        if (method.found)
            return sand_bind_method(object, method);
    }
    if (base.metaType().id() == qMetaTypeId<SandClassValue>())
    {
        const SandClassValue type = base.value<SandClassValue>();
        const SandMethod method = sand_find_method(type.value, name, true);
        if (method.found)
        {
            return QVariant::fromValue(SandCallable{
                [method](SandEnv &caller, const QVariantList &args)
                {
                    SandEnv methodEnv(&caller);
                    methodEnv.setLocal("__super_class",
                        QVariant::fromValue(SandClassValue{method.owner->parent}));
                    return method.callable.call(methodEnv, args);
                }});
        }
    }
    throw std::runtime_error(("unknown member: " + name).toStdString());
}
static QVariant sand_set_member(const QVariant &base, const QString &name, const QVariant &value)
{
    if (base.metaType().id() == QMetaType::QVariantMap)
    {
        QVariantMap members = base.toMap();
        members.insert(name, value);
        return members;
    }
    if (base.metaType().id() == qMetaTypeId<SandObjectValue>())
    {
        const SandObjectValue object = base.value<SandObjectValue>();
        if (!object.value)
            throw std::runtime_error("member assignment on an empty object");
        object.value->members.insert(name, value);
        return base;
    }
    if (base.metaType().id() == qMetaTypeId<SandWidgetRef>())
    {
        const SandWidgetRef widget = base.value<SandWidgetRef>();
        if (!widget.value)
            throw std::runtime_error("member assignment on a destroyed widget");
        widget.value->setProperty(name.toUtf8().constData(), value);
        return base;
    }
    throw std::runtime_error("member assignment requires an object or map");
}
static QVariant sand_member_call(SandEnv &env, const QVariant &base, const QString &name,
                                  const QVariantList &args)
{
    if (QWidget *widget = sand_widget_from_value(base))
        return sand_widget_call(widget, name, args);
    if (base.metaType().id() == qMetaTypeId<SandObjectValue>() ||
        base.metaType().id() == qMetaTypeId<SandClassValue>())
        return sand_call(sand_member(base, name), env, args);
    if (base.metaType().id() == qMetaTypeId<SandNamespaceValue>())
    {
        const SandNamespaceValue ns = base.value<SandNamespaceValue>();
        SandEnv namespaceEnv(ns.frame);
        return sand_call(namespaceEnv.get(name), namespaceEnv, args);
    }
    if (name == "length" || name == "size")
    {
        if (!args.isEmpty())
            throw std::runtime_error("length/size expects no arguments");
        if (base.metaType().id() == QMetaType::QString)
            return base.toString().size();
        if (base.metaType().id() == QMetaType::QVariantList)
            return base.toList().size();
        if (base.metaType().id() == QMetaType::QVariantMap)
            return base.toMap().size();
    }
    if (base.metaType().id() == QMetaType::QVariantMap && name == "get")
    {
        if (args.size() != 1)
            throw std::runtime_error("get() expects one argument");
        return base.toMap().value(sand_string(args.at(0)));
    }
    throw std::runtime_error(("unsupported member call: " + name).toStdString());
}
static QVariant sand_super_call(SandEnv &env, const QString &name, const QVariantList &args)
{
    const QVariant superValue = env.get("__super_class");
    if (superValue.metaType().id() != qMetaTypeId<SandClassValue>())
        throw std::runtime_error("super method called outside an instance method");
    const SandClassValue superClass = superValue.value<SandClassValue>();
    const SandMethod method = sand_find_method(superClass.value, name, false);
    if (!method.found)
        throw std::runtime_error(("unknown super method: " + name).toStdString());
    const QVariant self = env.get("self");
    if (self.metaType().id() != qMetaTypeId<SandObjectValue>())
        throw std::runtime_error("super method requires an object instance");
    SandEnv methodEnv(&env);
    methodEnv.setLocal("__super_class",
        QVariant::fromValue(SandClassValue{method.owner->parent}));
    QVariantList invocation{self};
    invocation.append(args);
    return method.callable.call(methodEnv, invocation);
}
static QVariant sand_new(SandEnv &env, const QString &name, const QVariantList &args)
{
    const QVariant classValue = env.get(name);
    if (classValue.metaType().id() != qMetaTypeId<SandClassValue>())
        throw std::runtime_error(("new requires class '" + name + "'").toStdString());
    const SandClassValue type = classValue.value<SandClassValue>();
    SandObjectValue object{std::make_shared<SandObject>()};
    object.value->type = type.value;
    const SandMethod init = sand_find_method(type.value, "init", false);
    if (init.found)
        sand_call(sand_bind_method(object, init), env, args);
    return QVariant::fromValue(object);
}

struct SandReactiveBinding;

struct SandWidgetRuntimeState
{
    QMap<QString, QVector<SandWidgetSlot>> callbacks;
    QMap<QString, QVector<QMetaObject::Connection>> connections;
    QSet<QString> declaredSignals;
    QVector<std::shared_ptr<SandReactiveBinding>> bindings;
};

struct SandReactiveBinding
{
    QPointer<QWidget> widget;
    QString property;
    std::function<QVariant()> evaluate;
    std::shared_ptr<SandDependencyObserver> observer;
};

static void sand_set_widget_property(QWidget *widget, const QString &name,
                                     const QVariant &value);
static void sand_refresh_binding(const std::shared_ptr<SandReactiveBinding> &binding);

static QHash<QWidget *, std::shared_ptr<SandWidgetRuntimeState>> &sand_widget_states()
{
    static QHash<QWidget *, std::shared_ptr<SandWidgetRuntimeState>> states;
    return states;
}
static SandWidgetRuntimeState &sand_widget_state(QWidget *widget)
{
    auto &states = sand_widget_states();
    auto &state = states[widget];
    if (!state)
    {
        state = std::make_shared<SandWidgetRuntimeState>();
        QObject::connect(widget, &QObject::destroyed,
                         [widget](QObject *) { sand_widget_states().remove(widget); });
    }
    return *state;
}

static void sand_refresh_binding(const std::shared_ptr<SandReactiveBinding> &binding)
{
    if (!binding->widget)
        return;
    QVector<SandEnv::Dependency> dependencies;
    QVariant value;
    {
        SandDependencyCapture capture;
        value = binding->evaluate();
        dependencies = std::move(capture.dependencies);
    }
    auto observer = std::make_shared<SandDependencyObserver>();
    const std::weak_ptr<SandReactiveBinding> weakBinding = binding;
    observer->update = [weakBinding]
    {
        if (const auto current = weakBinding.lock())
            sand_refresh_binding(current);
    };
    binding->observer = observer;
    for (const SandEnv::Dependency &dependency : dependencies)
    {
        if (const auto source = dependency.first.lock())
            source->observers[dependency.second].push_back(observer);
    }
    sand_set_widget_property(binding->widget.data(), binding->property, value);
}

static void sand_bind_widget_property(QWidget *widget, const QString &property,
                                      std::function<QVariant()> evaluate)
{
    if (!widget)
        throw std::runtime_error("cannot bind a property on a destroyed widget");
    auto binding = std::make_shared<SandReactiveBinding>();
    binding->widget = widget;
    binding->property = property;
    binding->evaluate = std::move(evaluate);
    sand_widget_state(widget).bindings.push_back(binding);
    sand_refresh_binding(binding);
}

static QWidget *sand_widget_from_value(const QVariant &value)
{
    if (value.metaType().id() != qMetaTypeId<SandWidgetRef>())
        return nullptr;
    return value.value<SandWidgetRef>().value.data();
}
static QWidget *sand_current_widget(SandEnv &env)
{
    return sand_widget_from_value(env.get("__current_widget"));
}
static QWidget *sand_create_widget(const QString &type, QWidget *parent)
{
    if (type == "Widget" || type == "QWidget")
        return new QWidget(parent);
    if (type == "Window" || type == "MainWindow" || type == "QMainWindow")
        return new QMainWindow(parent);
    if (type == "Button" || type == "PushButton" || type == "QPushButton")
        return new QPushButton(parent);
    if (type == "ToolButton" || type == "QToolButton")
        return new QToolButton(parent);
    if (type == "Label" || type == "QLabel")
        return new QLabel(parent);
    if (type == "LineEdit" || type == "QLineEdit")
        return new QLineEdit(parent);
    if (type == "TextEdit" || type == "QTextEdit")
        return new QTextEdit(parent);
    if (type == "TextBrowser" || type == "QTextBrowser")
        return new QTextBrowser(parent);
    if (type == "CheckBox" || type == "QCheckBox")
        return new QCheckBox(parent);
    if (type == "RadioButton" || type == "QRadioButton")
        return new QRadioButton(parent);
    if (type == "ComboBox" || type == "QComboBox")
        return new QComboBox(parent);
    if (type == "SpinBox" || type == "QSpinBox")
        return new QSpinBox(parent);
    if (type == "DoubleSpinBox" || type == "QDoubleSpinBox")
        return new QDoubleSpinBox(parent);
    if (type == "Slider" || type == "HorizontalSlider" || type == "QSlider")
        return new QSlider(Qt::Horizontal, parent);
    if (type == "VerticalSlider")
    {
        auto *widget = new QSlider(Qt::Vertical, parent);
        return widget;
    }
    if (type == "ScrollBar" || type == "QScrollBar")
        return new QScrollBar(Qt::Horizontal, parent);
    if (type == "ProgressBar" || type == "QProgressBar")
        return new QProgressBar(parent);
    if (type == "DateEdit" || type == "QDateEdit")
        return new QDateEdit(parent);
    if (type == "DateTimeEdit" || type == "QDateTimeEdit")
        return new QDateTimeEdit(parent);
    if (type == "GroupBox" || type == "QGroupBox")
        return new QGroupBox(parent);
    if (type == "TableWidget" || type == "QTableWidget")
        return new QTableWidget(parent);
    if (type == "TableView" || type == "QTableView")
        return new QTableView(parent);
    if (type == "TreeWidget" || type == "QTreeWidget")
        return new QTreeWidget(parent);
    if (type == "TreeView" || type == "QTreeView")
        return new QTreeView(parent);
    if (type == "TabWidget" || type == "QTabWidget")
        return new QTabWidget(parent);
    if (type == "ToolBox" || type == "QToolBox")
        return new QToolBox(parent);
    if (type == "ToolBar" || type == "QToolBar")
        return new QToolBar(parent);
    throw std::runtime_error(("unknown Qt widget type '" + type + "'").toStdString());
}
static QVariant sand_to_qt_value(const QVariant &value)
{
    if (value.metaType().id() == qMetaTypeId<BigDecimal>())
    {
        bool ok = false;
        const qlonglong integer = QString::fromStdString(value.value<BigDecimal>().to_string()).toLongLong(&ok);
        if (ok)
            return integer;
        return std::stod(value.value<BigDecimal>().to_string());
    }
    return value;
}
static QString sand_widget_property_name(const QString &name)
{
    static const QStringList aliases = {
        "Text", "Title", "Width", "Height", "X", "Y", "Visible", "Enabled",
        "Value", "CurrentIndex", "PlaceholderText", "ReadOnly", "Checked",
        "Minimum", "Maximum", "StyleSheet"};
    for (const QString &alias : aliases)
        if (name.compare(alias, Qt::CaseInsensitive) == 0)
            return alias;
    return name;
}
static void sand_set_widget_property(QWidget *widget, const QString &name, const QVariant &value)
{
    if (!widget)
        throw std::runtime_error("cannot set a property on a destroyed widget");
    const QString normalizedName = sand_widget_property_name(name);
    const QVariant qtValue = sand_to_qt_value(value);
    if (normalizedName == "Width")
    {
        widget->resize(static_cast<int>(sand_index_number(value)), widget->height());
        return;
    }
    if (normalizedName == "Height")
    {
        widget->resize(widget->width(), static_cast<int>(sand_index_number(value)));
        return;
    }
    if (normalizedName == "X")
    {
        widget->move(static_cast<int>(sand_index_number(value)), widget->y());
        return;
    }
    if (normalizedName == "Y")
    {
        widget->move(widget->x(), static_cast<int>(sand_index_number(value)));
        return;
    }
    if (normalizedName == "Visible")
    {
        widget->setVisible(sand_truth(value));
        return;
    }
    if (normalizedName == "Enabled")
    {
        widget->setEnabled(sand_truth(value));
        return;
    }
    QString property = normalizedName;
    if (normalizedName == "Text")
        property = "text";
    else if (normalizedName == "Title")
        property = "windowTitle";
    else if (normalizedName == "Value")
        property = "value";
    else if (normalizedName == "CurrentIndex")
        property = "currentIndex";
    else if (normalizedName == "PlaceholderText")
        property = "placeholderText";
    else if (normalizedName == "ReadOnly")
        property = "readOnly";
    else if (normalizedName == "Checked")
        property = "checked";
    else if (normalizedName == "Minimum")
        property = "minimum";
    else if (normalizedName == "Maximum")
        property = "maximum";
    else if (normalizedName == "StyleSheet")
        property = "styleSheet";
    if (!widget->setProperty(property.toUtf8().constData(), qtValue))
        throw std::runtime_error(("unknown Qt widget property '" + name + "'").toStdString());
}
static QVariant sand_get_widget_property(QWidget *widget, const QString &name)
{
    if (!widget)
        throw std::runtime_error("cannot read a property from a destroyed widget");
    const QString normalizedName = sand_widget_property_name(name);
    QString property = normalizedName;
    if (normalizedName == "Text")
        property = "text";
    else if (normalizedName == "Title")
        property = "windowTitle";
    else if (normalizedName == "Width")
        return sand_decimal(BigDecimal(widget->width()));
    else if (normalizedName == "Height")
        return sand_decimal(BigDecimal(widget->height()));
    else if (normalizedName == "X")
        return sand_decimal(BigDecimal(widget->x()));
    else if (normalizedName == "Y")
        return sand_decimal(BigDecimal(widget->y()));
    else if (normalizedName == "Visible")
        return sand_decimal(BigDecimal(widget->isVisible() ? 1 : 0));
    else if (normalizedName == "Enabled")
        return sand_decimal(BigDecimal(widget->isEnabled() ? 1 : 0));
    QVariant value = widget->property(property.toUtf8().constData());
    if (!value.isValid())
        throw std::runtime_error(("unknown Qt widget property '" + name + "'").toStdString());
    return value;
}
static void sand_add_widget_child(QWidget *parent, QWidget *child)
{
    if (!parent || !child)
        return;
    if (auto *tabs = qobject_cast<QTabWidget *>(parent))
        tabs->addTab(child, child->windowTitle());
    else if (auto *toolBox = qobject_cast<QToolBox *>(parent))
        toolBox->addItem(child, child->windowTitle());
    else if (parent->layout())
        parent->layout()->addWidget(child);
}
static void sand_dispatch_widget_signal(QWidget *widget, const QString &signal,
                                        const QVariantList &args = {})
{
    const auto stateIt = sand_widget_states().constFind(widget);
    if (stateIt == sand_widget_states().cend())
        return;
    const QVector<SandWidgetSlot> callbacks = stateIt.value()->callbacks.value(signal);
    for (const SandWidgetSlot &callback : callbacks)
    {
        SandEnv context(callback.context);
        callback.callable.call(context, args);
    }
}
static void sand_connect_widget_signal(QWidget *widget, const QString &signal,
                                       const QVariant &slot, SandEnv context)
{
    if (!widget || slot.metaType().id() != qMetaTypeId<SandCallable>())
        throw std::runtime_error("Qt signal connection requires a live widget and function");
    SandWidgetRuntimeState &state = sand_widget_state(widget);
    if (!state.declaredSignals.contains(signal) && signal != "clicked" && signal != "textChanged" &&
        signal != "valueChanged" && signal != "toggled" &&
        signal != "currentIndexChanged" && signal != "currentChanged" &&
        signal != "dateChanged" && signal != "dateTimeChanged")
        throw std::runtime_error(("unknown Qt signal '" + signal + "'").toStdString());
    const SandCallable callback = slot.value<SandCallable>();
    auto invoke = [callback, context]() mutable { callback.call(context, {}); };
    QMetaObject::Connection connection;
    if (auto *button = qobject_cast<QAbstractButton *>(widget))
    {
        if (signal == "clicked")
            connection = QObject::connect(button, &QAbstractButton::clicked, button,
                                          [invoke](bool) mutable { invoke(); });
        else if (signal == "toggled")
            connection = QObject::connect(button, &QAbstractButton::toggled, button,
                                          [invoke](bool) mutable { invoke(); });
    }
    if (auto *lineEdit = qobject_cast<QLineEdit *>(widget))
    {
        if (signal == "textChanged")
            connection = QObject::connect(lineEdit, &QLineEdit::textChanged, lineEdit,
                                          [invoke](const QString &) mutable { invoke(); });
    }
    if (auto *spinBox = qobject_cast<QSpinBox *>(widget))
    {
        if (signal == "valueChanged")
            connection = QObject::connect(spinBox, qOverload<int>(&QSpinBox::valueChanged), spinBox,
                                          [invoke](int) mutable { invoke(); });
    }
    if (auto *spinBox = qobject_cast<QDoubleSpinBox *>(widget))
    {
        if (signal == "valueChanged")
            connection = QObject::connect(spinBox, qOverload<double>(&QDoubleSpinBox::valueChanged), spinBox,
                                          [invoke](double) mutable { invoke(); });
    }
    if (auto *slider = qobject_cast<QSlider *>(widget))
    {
        if (signal == "valueChanged")
            connection = QObject::connect(slider, &QSlider::valueChanged, slider,
                                          [invoke](int) mutable { invoke(); });
    }
    if (auto *combo = qobject_cast<QComboBox *>(widget))
    {
        if (signal == "currentIndexChanged")
            connection = QObject::connect(combo, qOverload<int>(&QComboBox::currentIndexChanged), combo,
                                          [invoke](int) mutable { invoke(); });
    }
    if (auto *tabs = qobject_cast<QTabWidget *>(widget))
    {
        if (signal == "currentChanged")
            connection = QObject::connect(tabs, &QTabWidget::currentChanged, tabs,
                                          [invoke](int) mutable { invoke(); });
    }
    if (connection)
        state.connections[signal].push_back(connection);
    state.callbacks[signal].push_back(SandWidgetSlot{callback, context, connection});
}
static QVariant sand_widget_call(QWidget *widget, const QString &name, const QVariantList &args)
{
    if (!widget)
        throw std::runtime_error("method call on a destroyed widget");
    if (name == "show" && args.isEmpty()) { widget->show(); return {}; }
    if (name == "hide" && args.isEmpty()) { widget->hide(); return {}; }
    if (name == "close" && args.isEmpty()) { widget->close(); return {}; }
    if (name == "setFocus" && args.isEmpty()) { widget->setFocus(); return {}; }
    if (name == "click" && args.isEmpty())
    {
        if (auto *button = qobject_cast<QAbstractButton *>(widget))
        {
            button->click();
            return {};
        }
    }
    if (name == "setText" && args.size() == 1)
    {
        sand_set_widget_property(widget, "Text", args.at(0));
        return {};
    }
    if (name == "setWindowTitle" && args.size() == 1)
    {
        sand_set_widget_property(widget, "Title", args.at(0));
        return {};
    }
    if (name == "setEnabled" && args.size() == 1)
    {
        sand_set_widget_property(widget, "Enabled", args.at(0));
        return {};
    }
    if (name == "setVisible" && args.size() == 1)
    {
        sand_set_widget_property(widget, "Visible", args.at(0));
        return {};
    }
    if (name == "resize" && args.size() == 2)
    {
        widget->resize(sand_index_number(args.at(0)), sand_index_number(args.at(1)));
        return {};
    }
    if (name == "move" && args.size() == 2)
    {
        widget->move(sand_index_number(args.at(0)), sand_index_number(args.at(1)));
        return {};
    }
    if (name == "text" && args.isEmpty())
        return sand_get_widget_property(widget, "Text");
    throw std::runtime_error(("unsupported widget method '" + name + "'").toStdString());
}
static void sand_disconnect_widget_signal(QWidget *widget, const QString &signal,
                                          const QVariant &slot = {})
{
    if (!widget)
        return;
    auto &states = sand_widget_states();
    auto state = states.find(widget);
    if (state == states.end())
        return;
    if (signal.isEmpty())
    {
        for (auto it = state.value()->callbacks.begin(); it != state.value()->callbacks.end(); ++it)
            for (const SandWidgetSlot &callback : it.value())
                if (callback.connection)
                    QObject::disconnect(callback.connection);
        state.value()->callbacks.clear();
        state.value()->connections.clear();
        return;
    }
    auto callbacks = state.value()->callbacks.find(signal);
    if (callbacks == state.value()->callbacks.end())
        return;
    if (!slot.isValid())
    {
        for (const SandWidgetSlot &callback : callbacks.value())
            if (callback.connection)
                QObject::disconnect(callback.connection);
        state.value()->callbacks.remove(signal);
        state.value()->connections.remove(signal);
        return;
    }
    if (slot.metaType().id() != qMetaTypeId<SandCallable>())
        throw std::runtime_error("disconnect target must be a function");
    const auto target = slot.value<SandCallable>().identity;
    for (int i = callbacks->size() - 1; i >= 0; --i)
    {
        if (callbacks->at(i).callable.identity == target)
        {
            if (callbacks->at(i).connection)
                QObject::disconnect(callbacks->at(i).connection);
            callbacks->removeAt(i);
        }
    }
    if (callbacks->isEmpty())
        state.value()->callbacks.remove(signal);
    state.value()->connections.remove(signal);
    for (const SandWidgetSlot &callback : state.value()->callbacks.value(signal))
        if (callback.connection)
            state.value()->connections[signal].push_back(callback.connection);
}
static void sand_emit_widget_signal(QWidget *widget, const QString &signal,
                                    const QVariantList &args)
{
    if (!widget)
        throw std::runtime_error("cannot emit a signal from a destroyed widget");
    const auto state = sand_widget_states().constFind(widget);
    if (state == sand_widget_states().cend() || !state.value()->declaredSignals.contains(signal))
        throw std::runtime_error(("unknown custom signal '" + signal + "'").toStdString());
    sand_dispatch_widget_signal(widget, signal, args);
}

void exit(){
    QCoreApplication::exit();
}
)CPP";
    }

    void emitFunction(std::ostringstream &out, ASTNode *node, size_t id)
    {
        out << "static QVariant " << functionName(id)
            << "(SandEnv &caller, const QVariantList &args)\n{\n"
            << "    SandEnv env(&caller);\n";
        size_t positional = 0;
        bool variadic = false;
        for (size_t i = 0; i + 1 < node->children.size(); ++i)
        {
            ASTNode *param = node->children[i].get();
            if (param->children.empty())
                continue;
            std::string name = param->children[0]->val;
            if (name.rfind("...", 0) == 0)
            {
                variadic = true;
                name = name.substr(3);
                out << "    QVariantList rest;\n"
                    << "    for (qsizetype i = " << positional << "; i < args.size(); ++i) rest.push_back(args.at(i));\n"
                    << "    env.setLocal(" << cpp_string(name) << ", rest);\n";
                break;
            }
            out << "    if (args.size() > " << positional << ")\n"
                << "        env.set(" << cpp_string(name) << ", args.at(" << positional << "));\n"
                << "    else\n    {\n";
            if (param->children.size() > 1)
            {
                out << "        env.set(" << cpp_string(name) << ", " << expression(param->children[1].get(), "env") << ");\n";
            }
            else
            {
                out << "        throw std::runtime_error(\"missing required argument: "
                    << name << "\");\n";
            }
            out << "    }\n";
            ++positional;
        }
        if (!variadic)
        {
            out << "    if (args.size() > " << positional
                << ") throw std::runtime_error(\"too many function arguments\");\n";
        }
        emitStatements(out, node->children.back().get(), "env", 1, false);
        out << "    return {};\n}\n\n";
    }

    std::string expression(ASTNode *node, const std::string &env)
    {
        if (!node)
            return "QVariant()";
        switch (node->kind)
        {
        case ASTNode::LIT_NUM:
        {
            const NumValue *value = node->literal.as_num();
            return "QVariant::fromValue(BigDecimal(" +
                   cpp_string(value ? value->value.to_string() : "0") + "))";
        }
        case ASTNode::LIT_STR:
        {
            const StrValue *value = node->literal.as_str();
            return "QVariant(QString::fromUtf8(" + cpp_string(value ? value->value : "") + "))";
        }
        case ASTNode::LIT_REGEX:
            return "QVariant(QString::fromUtf8(" + cpp_string(node->val) + "))";
        case ASTNode::LIT_NULL:
            return "QVariant()";
        case ASTNode::VAR:
            return env + ".get(QString::fromUtf8(" + cpp_string(node->val) + "))";
        case ASTNode::ARRAY_LIT:
        {
            std::string result = "QVariant(QVariantList{";
            for (size_t i = 0; i < node->children.size(); ++i)
            {
                if (i)
                    result += ", ";
                result += expression(node->children[i].get(), env);
            }
            return result + "})";
        }
        case ASTNode::DICT_LIT:
        {
            std::string result = "QVariant(QVariantMap{";
            for (size_t i = 0; i + 1 < node->children.size(); i += 2)
            {
                if (i)
                    result += ", ";
                result += "{sand_string(" + expression(node->children[i].get(), env) + "), " +
                          expression(node->children[i + 1].get(), env) + "}";
            }
            return result + "})";
        }
        case ASTNode::RANGE:
        {
            std::string args = "QVariantList{";
            for (size_t i = 0; i < node->children.size(); ++i)
            {
                if (i)
                    args += ", ";
                args += expression(node->children[i].get(), env);
            }
            return "sand_range(" + args + "})";
        }
        case ASTNode::INDEX:
            return "sand_index(" + env + ".get(QString::fromUtf8(" + cpp_string(node->val) + ")), " +
                   expression(node->children[0].get(), env) + ")";
        case ASTNode::MEMBER_ACCESS:
            return "sand_member(" + expression(node->children[0].get(), env) + ", QString::fromUtf8(" +
                   cpp_string(node->val) + "))";
        case ASTNode::MEMBER_CALL:
        {
            std::string args = "QVariantList{";
            for (size_t i = 1; i < node->children.size(); ++i)
            {
                if (i > 1)
                    args += ", ";
                args += expression(node->children[i].get(), env);
            }
            if (node->children[0]->kind == ASTNode::VAR &&
                node->children[0]->val == "super")
                return "sand_super_call(" + env + ", QString::fromUtf8(" +
                       cpp_string(node->val) + "), " + args + "})";
            return "sand_member_call(" + env + ", " + expression(node->children[0].get(), env) +
                   ", QString::fromUtf8(" + cpp_string(node->val) + "), " + args + "})";
        }
        case ASTNode::NEW_OBJ:
        {
            std::string args = "QVariantList{";
            for (size_t i = 0; i < node->children.size(); ++i)
            {
                if (i)
                    args += ", ";
                args += expression(node->children[i].get(), env);
            }
            return "sand_new(" + env + ", QString::fromUtf8(" + cpp_string(node->val) +
                   "), " + args + "})";
        }
        case ASTNode::CALL:
        {
            std::string args = "QVariantList{";
            for (size_t i = 0; i < node->children.size(); ++i)
            {
                if (i)
                    args += ", ";
                args += expression(node->children[i].get(), env);
            }
            return "sand_invoke(" + env + ", QString::fromUtf8(" + cpp_string(node->val) + "), " +
                   args + "})";
        }
        case ASTNode::UNARY:
            if (node->val == "-" )
                return "sand_decimal(BigDecimal(\"0\") - sand_number(" +
                       expression(node->children[0].get(), env) + "))";
            if (node->val == "!" || node->val == "not")
                return "sand_decimal(BigDecimal(sand_truth(" +
                       expression(node->children[0].get(), env) + ") ? 0 : 1))";
            break;
        case ASTNode::BINARY:
        {
            const std::string left = expression(node->children[0].get(), env);
            const std::string right = expression(node->children[1].get(), env);
            if (node->val == "+")
                return "sand_add(" + left + ", " + right + ")";
            if (node->val == "&&" || node->val == "and")
                return "sand_decimal(BigDecimal((sand_truth(" + left + ") && sand_truth(" + right + ")) ? 1 : 0))";
            if (node->val == "||" || node->val == "or")
                return "sand_decimal(BigDecimal((sand_truth(" + left + ") || sand_truth(" + right + ")) ? 1 : 0))";
            if (node->val == "==" || node->val == "!=")
            {
                const std::string condition = node->val == "==" ? "sand_equal(" : "!sand_equal(";
                return "sand_decimal(BigDecimal((" + condition + left + ", " + right + ")) ? 1 : 0))";
            }
            if (node->val == "<" || node->val == ">" || node->val == "<=" || node->val == ">=")
            {
                if (node->val == "<")
                    return "sand_decimal(BigDecimal((sand_compare(" + left + ", " + right + ") < 0) ? 1 : 0))";
                if (node->val == ">")
                    return "sand_decimal(BigDecimal((sand_compare(" + left + ", " + right + ") > 0) ? 1 : 0))";
                if (node->val == "<=")
                    return "sand_decimal(BigDecimal((sand_compare(" + left + ", " + right + ") <= 0) ? 1 : 0))";
                return "sand_decimal(BigDecimal((sand_compare(" + left + ", " + right + ") >= 0) ? 1 : 0))";
            }
            if (node->val == "-" || node->val == "*" || node->val == "/")
                return "sand_compound(" + left + ", QString::fromUtf8(" +
                       cpp_string(node->val) + "), " + right + ")";
            if (node->val == "^")
                return "sand_decimal(sand_power_decimal(sand_numeric_value(" + left +
                       "), sand_numeric_value(" + right + ")))";
            if (node->val == "->")
                return "sand_regex_match(" + left + ", " + right + ")";
            break;
        }
        case ASTNode::LAMBDA_EXPR:
        {
            const std::string capture = "sand_capture_" + std::to_string(nextTemporary++);
            std::ostringstream lambda;
            lambda << "QVariant::fromValue(SandCallable{[" << capture << " = " << env
                   << "](SandEnv &, const QVariantList &args) mutable -> QVariant { SandEnv local(&"
                   << capture << "); ";
            size_t arg = 0;
            bool variadic = false;
            for (size_t i = 0; i + 1 < node->children.size(); ++i)
            {
                ASTNode *param = node->children[i].get();
                if (param->children.empty())
                    continue;
                std::string name = param->children[0]->val;
                if (name.rfind("...", 0) == 0)
                {
                    variadic = true;
                    name = name.substr(3);
                    lambda << "QVariantList rest; for (qsizetype i = " << arg
                           << "; i < args.size(); ++i) rest.push_back(args.at(i)); "
                           << "local.setLocal(QString::fromUtf8(" << cpp_string(name) << "), rest); ";
                    break;
                }
                lambda << "if (args.size() > " << arg << ") local.set(QString::fromUtf8("
                       << cpp_string(name) << "), args.at(" << arg << ")); else { ";
                if (param->children.size() > 1)
                    lambda << "local.set(QString::fromUtf8(" << cpp_string(name) << "), "
                           << expression(param->children[1].get(), "local") << "); ";
                else
                    lambda << "throw std::runtime_error(\"missing required argument: "
                           << name << "\"); ";
                lambda << "} ";
                ++arg;
            }
            if (!variadic)
                lambda << "if (args.size() > " << arg
                       << ") throw std::runtime_error(\"too many function arguments\"); ";
            std::ostringstream body;
            emitStatements(body, node->children.back().get(), "local", 0, false);
            lambda << body.str() << "return {}; }})";
            return lambda.str();
        }
        default:
            break;
        }
        unsupported(node, "expression node " + std::to_string(static_cast<int>(node->kind)));
    }

    std::string condition(ASTNode *node, const std::string &subject, const std::string &env)
    {
        if (node && node->kind == ASTNode::BINARY &&
            (node->val == "&&" || node->val == "and" || node->val == "||" || node->val == "or"))
        {
            const std::string op = (node->val == "&&" || node->val == "and") ? "&&" : "||";
            return "(" + condition(node->children[0].get(), subject, env) + " " + op + " " +
                   condition(node->children[1].get(), subject, env) + ")";
        }
        return "(" + subject + " == " + expression(node, env) + ")";
    }

    void emitStatements(std::ostringstream &out, ASTNode *block, const std::string &env,
                        int indent, bool topLevel, bool singleStatement = false)
    {
        if (!block)
            return;
        const auto emitNode = [&](ASTNode *node)
        {
            const std::string pad(static_cast<size_t>(indent) * 4, ' ');
            switch (node->kind)
            {
            case ASTNode::PROGRAM:
                emitStatements(out, node, env, indent, topLevel);
                break;
            case ASTNode::FORWARD_DECL:
                break;
            case ASTNode::FUNC_DEF:
            {
                const auto found = functionIds.find(node);
                if (found == functionIds.end())
                    unsupported(node, "function definition");
                out << pad << env << ".set(" << "QString::fromUtf8(" << cpp_string(node->val)
                    << "), QVariant::fromValue(SandCallable{&" << functionName(found->second) << "}));\n";
                break;
            }
            case ASTNode::ASSIGN:
                if (node->val == "_expr")
                {
                    ASTNode *expr = node->children[0].get();
                    if (expr->kind == ASTNode::SLOT_CONNECT_EXPR)
                        emitWidgetConnect(out, expr, env, indent);
                    else if (expr->kind == ASTNode::SLOT_DISCONNECT_EXPR)
                        emitWidgetDisconnect(out, expr, env, indent);
                    else
                        out << pad << "(void)(" << expression(expr, env) << ");\n";
                }
                else
                    out << pad << env << ".set(QString::fromUtf8(" << cpp_string(node->val) << "), "
                        << expression(node->children[0].get(), env) << ");\n";
                break;
            case ASTNode::INDEX_ASSIGN:
                out << pad << env << ".set(QString::fromUtf8(" << cpp_string(node->val)
                    << "), sand_set_index(" << env << ".get(QString::fromUtf8(" << cpp_string(node->val)
                    << ")), " << expression(node->children[0].get(), env) << ", "
                    << expression(node->children[1].get(), env) << "));\n";
                break;
            case ASTNode::MEMBER_ASSIGN:
                if (node->children[0]->kind != ASTNode::VAR)
                    unsupported(node, "assignment through a non-variable member expression");
                out << pad << env << ".set(QString::fromUtf8(" << cpp_string(node->children[0]->val)
                    << "), sand_set_member(" << expression(node->children[0].get(), env)
                    << ", QString::fromUtf8(" << cpp_string(node->val) << "), "
                    << expression(node->children[1].get(), env) << "));\n";
                break;
            case ASTNode::COMPOUND_ASSIGN:
            {
                const size_t separator = node->val.find(':');
                const std::string target = node->val.substr(0, separator);
                const std::string op = node->val.substr(separator + 1);
                if (target == "INDEX")
                    unsupported(node, "compound assignment to an indexed value");
                out << pad << env << ".set(QString::fromUtf8(" << cpp_string(target) << "), "
                    << "sand_compound(" << env << ".get(QString::fromUtf8(" << cpp_string(target)
                    << ")), QString::fromUtf8(" << cpp_string(op.substr(0, 1)) << "), "
                    << expression(node->children[0].get(), env) << "));\n";
                break;
            }
            case ASTNode::INCDEC:
            {
                if (node->val.rfind("INDEX", 0) == 0)
                    unsupported(node, "incrementing an indexed value");
                const std::string name = node->val.substr(0, node->val.size() - 2);
                const std::string delta = node->val.find("++") != std::string::npos ? "+" : "-";
                out << pad << env << ".set(QString::fromUtf8(" << cpp_string(name)
                    << "), sand_compound(" << env << ".get(QString::fromUtf8(" << cpp_string(name)
                    << ")), QString::fromUtf8(\"" << delta << "\"), "
                    << "QVariant::fromValue(BigDecimal(\"1\"))));\n";
                break;
            }
            case ASTNode::IF:
                emitIfStatement(out, node, env, indent, topLevel);
                break;
            case ASTNode::WHILE:
                out << pad << "while (sand_truth(" << expression(node->children[0].get(), env) << ")) {\n";
                emitStatements(out, node->children[1].get(), env, indent + 1, topLevel);
                out << pad << "}\n";
                break;
            case ASTNode::FOR_IN:
            {
                const std::string item = "sand_item_" + std::to_string(nextTemporary++);
                const std::string loopEnv = "sand_loop_" + std::to_string(nextTemporary++);
                out << pad << "for (const QVariant &" << item << " : sand_iterable("
                    << expression(node->children[0].get(), env) << ")) {\n"
                    << pad << "    SandEnv " << loopEnv << "(&" << env << ");\n"
                    << pad << "    " << loopEnv << ".setLocal(QString::fromUtf8("
                    << cpp_string(node->val) << "), " << item << ");\n";
                emitStatements(out, node->children[1].get(), loopEnv, indent + 1, topLevel);
                out << pad << "}\n";
                break;
            }
            case ASTNode::SWITCH:
            {
                const std::string subject = "sand_switch_" + std::to_string(nextTemporary++);
                out << pad << "{ const QVariant " << subject << " = "
                    << expression(node->children[0].get(), env) << ";\n";
                bool first = true;
                for (size_t i = 1; i < node->children.size(); ++i)
                {
                    ASTNode *branch = node->children[i].get();
                    if (branch->kind != ASTNode::CASE_PATTERN)
                        continue;
                    const bool isDefault = branch->val == "default" || branch->val == "zhumipingan";
                    std::string test = isDefault ? "true" : condition(branch->children[0].get(), subject, env);
                    const std::string guard = expression(branch->children[1].get(), env);
                    out << pad << (first ? "    if (" : "    else if (") << test
                        << " && sand_truth(" << guard << ")) {\n";
                    emitSingleStatement(out, branch->children[2].get(), env, indent + 2, topLevel);
                    out << pad << "    }\n";
                    first = false;
                }
                out << pad << "}\n";
                break;
            }
            case ASTNode::RETURN:
                if (topLevel)
                    out << pad << "return 0;\n";
                else
                    out << pad << "return " << expression(node->children[0].get(), env) << ";\n";
                break;
            case ASTNode::BREAK:
                out << pad << "break;\n";
                break;
            case ASTNode::CONTINUE:
                out << pad << "continue;\n";
                break;
            case ASTNode::IMPORT:
                unsupported(node, "SandScript module imports");
                break;
            case ASTNode::WIDGET_DECL:
                emitWidget(out, node, env, indent, topLevel);
                break;
            case ASTNode::WIDGET_PROP:
                emitWidgetProperty(out, node, "sand_current_widget(" + env + ")", env, indent);
                break;
            case ASTNode::WIDGET_CLASS_DEF:
                break;
            case ASTNode::WIDGET_EXPORT_PROP:
            case ASTNode::WIDGET_EXPORT_WIDGET:
            case ASTNode::WIDGET_EXPORT_SIGNAL:
                unsupported(node, "widget exports outside a widget class");
                break;
            case ASTNode::CLASS_DEF:
            {
                const std::string classValue = "sand_class_" + std::to_string(nextTemporary++);
                out << pad << "{ SandClassValue " << classValue << "; "
                    << classValue << ".value = std::make_shared<SandClass>(); "
                    << classValue << ".value->name = QString::fromUtf8(" << cpp_string(node->val) << "); ";
                if (!node->val2.empty())
                {
                    out << "QVariant base = " << env << ".get(QString::fromUtf8("
                        << cpp_string(node->val2) << ")); "
                        << "if (base.metaType().id() != qMetaTypeId<SandClassValue>()) "
                        << "throw std::runtime_error(\"unknown base class\"); "
                        << classValue << ".value->parent = base.value<SandClassValue>().value; ";
                }
                for (const auto &methodNode : node->children)
                {
                    const auto methodId = functionIds.find(methodNode.get());
                    if (methodId == functionIds.end())
                        unsupported(methodNode.get(), "class method");
                    const size_t delimiter = methodNode->val.find('|');
                    const std::string methodName = methodNode->val.substr(0, delimiter);
                    const std::string mode = delimiter == std::string::npos
                        ? "instance" : methodNode->val.substr(delimiter + 1);
                    const std::string member = mode == "static"
                        ? "staticMethods" : "instanceMethods";
                    out << classValue << ".value->" << member
                        << ".insert(QString::fromUtf8(" << cpp_string(methodName)
                        << "), SandCallable{&" << functionName(methodId->second) << "}); ";
                }
                out << env << ".set(QString::fromUtf8(" << cpp_string(node->val)
                    << "), QVariant::fromValue(" << classValue << ")); }\n";
                break;
            }
            case ASTNode::NAMESPACE_DEF:
            {
                const std::string namespaceEnv = "sand_namespace_" + std::to_string(nextTemporary++);
                out << pad << "{ SandEnv " << namespaceEnv << "(&" << env << ");\n";
                emitStatements(out, node, namespaceEnv, indent + 1, false);
                out << pad << "    " << env << ".set(QString::fromUtf8(" << cpp_string(node->val)
                    << "), QVariant::fromValue(SandNamespaceValue{" << namespaceEnv << ".frame}));\n"
                    << pad << "}\n";
                break;
            }
                break;
            case ASTNode::SLOT_CONNECT_EXPR:
                emitWidgetConnect(out, node, env, indent);
                break;
            case ASTNode::SLOT_DISCONNECT_EXPR:
                emitWidgetDisconnect(out, node, env, indent);
                break;
            case ASTNode::EMIT_EXPR:
                emitWidgetSignal(out, node, env, indent);
                break;
            default:
                out << pad << "(void)(" << expression(node, env) << ");\n";
                break;
            }
        };
        if (singleStatement)
        {
            emitNode(block);
            return;
        }
        for (const auto &child : block->children)
            emitNode(child.get());
    }

    void emitSingleStatement(std::ostringstream &out, ASTNode *node, const std::string &env,
                             int indent, bool topLevel)
    {
        if (node && node->kind == ASTNode::IF)
        {
            emitIfStatement(out, node, env, indent, topLevel);
            return;
        }
        out << std::string(static_cast<size_t>(indent) * 4, ' ') << "{\n";
        emitStatements(out, node, env, indent + 1, topLevel, true);
        out << std::string(static_cast<size_t>(indent) * 4, ' ') << "}\n";
    }

    void emitIfStatement(std::ostringstream &out, ASTNode *node, const std::string &env,
                         int indent, bool topLevel)
    {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        out << pad << "if (sand_truth(" << expression(node->children[0].get(), env) << ")) {\n";
        emitStatements(out, node->children[1].get(), env, indent + 1, topLevel);
        out << pad << "}";
        if (node->children.size() > 2)
        {
            ASTNode *otherwise = node->children[2].get();
            if (otherwise->kind == ASTNode::IF)
            {
                out << " else\n";
                emitIfStatement(out, otherwise, env, indent, topLevel);
                return;
            }
            out << " else {\n";
            emitStatements(out, otherwise, env, indent + 1, topLevel);
            out << pad << "}";
        }
        out << "\n";
    }

    std::string signalSource(ASTNode *node, const std::string &env)
    {
        return "sand_widget_from_value(" + expression(node, env) + ")";
    }

    void emitWidgetConnect(std::ostringstream &out, ASTNode *node, const std::string &env, int indent)
    {
        if (node->children.size() < 2)
            unsupported(node, "malformed signal connection");
        std::string signal;
        ASTNode *source = nullptr;
        if (node->val.rfind("qt:", 0) == 0)
        {
            signal = node->val.substr(3);
            source = node->children[0].get();
        }
        else if (node->children[0]->kind == ASTNode::MEMBER_ACCESS)
        {
            signal = node->children[0]->val;
            source = node->children[0]->children[0].get();
        }
        else
        {
            unsupported(node, "signal connection without an explicit signal member");
        }
        out << std::string(static_cast<size_t>(indent) * 4, ' ')
            << "sand_connect_widget_signal(" << signalSource(source, env)
            << ", QString::fromUtf8(" << cpp_string(signal) << "), "
            << expression(node->children[1].get(), env) << ", " << env << ");\n";
    }

    void emitWidgetDisconnect(std::ostringstream &out, ASTNode *node, const std::string &env,
                              int indent)
    {
        if (node->children.empty())
            unsupported(node, "malformed signal disconnection");
        ASTNode *signalExpr = node->children[0].get();
        if (signalExpr->kind != ASTNode::MEMBER_ACCESS)
            unsupported(node, "signal disconnection without an explicit signal member");
        const std::string signalName = node->val == "all" ? "" : signalExpr->val;
        out << std::string(static_cast<size_t>(indent) * 4, ' ')
            << "sand_disconnect_widget_signal(" << signalSource(signalExpr->children[0].get(), env)
            << ", QString::fromUtf8(" << cpp_string(signalName) << "), "
            << (node->val == "all" || node->children.size() < 2
                    ? "QVariant()"
                    : expression(node->children[1].get(), env))
            << ");\n";
    }

    void emitWidgetSignal(std::ostringstream &out, ASTNode *node, const std::string &env,
                          int indent)
    {
        if (node->children.empty())
            unsupported(node, "malformed emit statement");
        ASTNode *signalExpr = node->children[0].get();
        ASTNode *source = nullptr;
        std::string signal;
        std::string args = "QVariantList{";
        if (signalExpr->kind == ASTNode::CALL)
        {
            signal = signalExpr->val;
            source = nullptr;
            for (size_t i = 0; i < signalExpr->children.size(); ++i)
            {
                if (i)
                    args += ", ";
                args += expression(signalExpr->children[i].get(), env);
            }
        }
        else if (signalExpr->kind == ASTNode::MEMBER_CALL)
        {
            signal = signalExpr->val;
            source = signalExpr->children[0].get();
            for (size_t i = 1; i < signalExpr->children.size(); ++i)
            {
                if (i > 1)
                    args += ", ";
                args += expression(signalExpr->children[i].get(), env);
            }
        }
        else if (signalExpr->kind == ASTNode::VAR)
        {
            signal = signalExpr->val;
        }
        else if (signalExpr->kind == ASTNode::MEMBER_ACCESS)
        {
            signal = signalExpr->val;
            source = signalExpr->children[0].get();
        }
        else
        {
            unsupported(node, "emit expression other than a signal name or call");
        }
        args += "}";
        const std::string widget = source
            ? signalSource(source, env)
            : "sand_widget_from_value(" + env + ".get(QString::fromUtf8(\"self\")))";
        out << std::string(static_cast<size_t>(indent) * 4, ' ')
            << "sand_emit_widget_signal(" << widget << ", QString::fromUtf8("
            << cpp_string(signal) << "), " << args << ");\n";
    }

    void emitWidgetProperty(std::ostringstream &out, ASTNode *property, const std::string &widget,
                            const std::string &env, int indent)
    {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        if (property->val == "Ident")
        {
            if (property->children.empty() || property->children[0]->kind != ASTNode::VAR)
                unsupported(property, "widget Ident must name a bare identifier");
            out << pad << env << ".setGlobal(QString::fromUtf8("
                << cpp_string(property->children[0]->val)
                << "), QVariant::fromValue(SandWidgetRef{" << widget << "}));\n";
            return;
        }
        out << pad << "sand_bind_widget_property(" << widget << ", QString::fromUtf8("
            << cpp_string(property->val) << "), [sand_property_env = " << env
            << "]() mutable { return "
            << expression(property->children[0].get(), "sand_property_env") << "; });\n";
    }

    void emitExportedWidget(std::ostringstream &out, ASTNode *node, const std::string &parent,
                            const std::string &env, int indent, bool topLevel)
    {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        const std::string widget = "sand_export_widget_" + std::to_string(nextTemporary++);
        const std::string childEnv = "sand_export_env_" + std::to_string(nextTemporary++);
        out << pad << "{ QWidget *" << widget << " = sand_create_widget(QString::fromUtf8(\"Widget\"), "
            << parent << "); sand_add_widget_child(" << parent << ", " << widget << ");\n"
            << pad << "    SandEnv " << childEnv << "(&" << env << ");\n"
            << pad << "    " << childEnv << ".setLocal(\"__current_widget\", QVariant::fromValue(SandWidgetRef{"
            << widget << "}));\n"
            << pad << "    " << childEnv << ".setLocal(\"self\", QVariant::fromValue(SandWidgetRef{"
            << widget << "}));\n"
            << pad << "    " << childEnv << ".setGlobal(QString::fromUtf8(" << cpp_string(node->val)
            << "), QVariant::fromValue(SandWidgetRef{" << widget << "}));\n";
        for (const auto &child : node->children)
        {
            if (child->kind == ASTNode::WIDGET_PROP)
                emitWidgetProperty(out, child.get(), widget, childEnv, indent + 1);
            else
                emitStatements(out, child.get(), childEnv, indent + 1, topLevel, true);
        }
        out << pad << "}\n";
    }

    void emitWidget(std::ostringstream &out, ASTNode *node, const std::string &env,
                    int indent, bool topLevel)
    {
        const std::string pad(static_cast<size_t>(indent) * 4, ' ');
        const std::string widget = "sand_widget_" + std::to_string(nextTemporary++);
        const std::string widgetEnv = "sand_widget_env_" + std::to_string(nextTemporary++);
        auto classIt = widgetClasses.find(node->val);
        ASTNode *widgetClass = classIt == widgetClasses.end() ? nullptr : classIt->second;
        const std::string type = widgetClass
            ? (widgetClass->val2.empty() ? "Widget" : widgetClass->val2)
            : node->val;
        const std::string parent = "sand_parent_" + std::to_string(nextTemporary++);
        out << pad << "{ QWidget *" << parent << " = sand_current_widget(" << env << ");\n"
            << pad << "    QWidget *" << widget << " = sand_create_widget(QString::fromUtf8("
            << cpp_string(type) << "), " << parent << ");\n"
            << pad << "    sand_add_widget_child(" << parent << ", " << widget << ");\n"
            << pad << "    SandEnv " << widgetEnv << "(&" << env << ");\n"
            << pad << "    " << widgetEnv << ".setLocal(\"__current_widget\", QVariant::fromValue(SandWidgetRef{"
            << widget << "}));\n"
            << pad << "    " << widgetEnv << ".setLocal(\"self\", QVariant::fromValue(SandWidgetRef{"
            << widget << "}));\n";
        if (widgetClass)
        {
            for (const auto &exported : widgetClass->children)
            {
                if (exported->kind == ASTNode::WIDGET_EXPORT_PROP)
                    emitWidgetProperty(out, exported.get(), widget, widgetEnv, indent + 1);
                else if (exported->kind == ASTNode::WIDGET_EXPORT_WIDGET)
                    emitExportedWidget(out, exported.get(), widget, widgetEnv, indent + 1, topLevel);
                else if (exported->kind == ASTNode::WIDGET_EXPORT_SIGNAL)
                    out << pad << "    sand_widget_state(" << widget << ").declaredSignals.insert(QString::fromUtf8("
                        << cpp_string(exported->val) << "));\n";
            }
        }
        for (const auto &child : node->children)
        {
            if (child->kind == ASTNode::WIDGET_PROP)
                emitWidgetProperty(out, child.get(), widget, widgetEnv, indent + 1);
            else
                emitStatements(out, child.get(), widgetEnv, indent + 1, topLevel, true);
        }
        out << pad << "    if (!" << parent << ") " << widget << "->show();\n"
            << pad << "}\n";
    }
};
} // namespace

std::string transpile_to_qt_cpp(ASTNode *program)
{
    return CppTranspiler().translate(program, {}, {});
}

std::string transpile_to_qt_cpp(ASTNode *program,
                                const std::filesystem::path &inputPath,
                                const std::filesystem::path &executablePath)
{
    return CppTranspiler().translate(program, inputPath, executablePath);
}

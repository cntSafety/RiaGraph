#include "function/string/vector_string_functions.h"

#include <limits>

#include "binder/expression/expression.h"
#include "common/exception/overflow.h"
#include "function/string/functions/array_extract_function.h"
#include "function/string/functions/contains_function.h"
#include "function/string/functions/ends_with_function.h"
#include "function/string/functions/left_operation.h"
#include "function/string/functions/lpad_function.h"
#include "function/string/functions/regexp_extract_all_function.h"
#include "function/string/functions/regexp_extract_function.h"
#include "function/string/functions/regexp_matches_function.h"
#include "function/string/functions/regexp_split_to_array_function.h"
#include "function/string/functions/repeat_function.h"
#include "function/string/functions/right_function.h"
#include "function/string/functions/rpad_function.h"
#include "function/string/functions/starts_with_function.h"
#include "function/string/functions/substr_function.h"
#include <format>

using namespace riag::common;

namespace riag {
namespace function {

void BaseLowerUpperFunction::operation(string_t& input, string_t& result,
    ValueVector& resultValueVector, bool isUpper) {
    uint32_t resultLen = getResultLen((char*)input.getData(), input.len, isUpper);
    result.len = resultLen;
    if (resultLen <= string_t::SHORT_STR_LENGTH) {
        convertCase((char*)result.prefix, input.len, (char*)input.getData(), isUpper);
    } else {
        StringVector::reserveString(&resultValueVector, result, resultLen);
        auto buffer = reinterpret_cast<char*>(result.overflowPtr);
        convertCase(buffer, input.len, (char*)input.getData(), isUpper);
        memcpy(result.prefix, buffer, string_t::PREFIX_LENGTH);
    }
}

void BaseStrOperation::operation(string_t& input, string_t& result, ValueVector& resultValueVector,
    uint32_t (*strOperation)(char* data, uint32_t len)) {
    if (input.len <= string_t::SHORT_STR_LENGTH) {
        memcpy(result.prefix, input.prefix, input.len);
        result.len = strOperation((char*)result.prefix, input.len);
    } else {
        StringVector::reserveString(&resultValueVector, result, input.len);
        auto buffer = reinterpret_cast<char*>(result.overflowPtr);
        memcpy(buffer, input.getData(), input.len);
        result.len = strOperation(buffer, input.len);
        memcpy(result.prefix, buffer,
            result.len < string_t::PREFIX_LENGTH ? result.len : string_t::PREFIX_LENGTH);
    }
}

void Repeat::operation(string_t& left, int64_t& right, string_t& result,
    ValueVector& resultValueVector) {
    // A negative count repeats nothing, as a negative pad length in lpad/rpad pads nothing.
    // An empty pattern is the same case, and must not loop right times over nothing.
    if (right <= 0 || left.len == 0) {
        result.len = 0;
        return;
    }
    // string_t keeps its length in 32 bits: validate the product in 64 bits before anything is
    // allocated or written.
    if (static_cast<uint64_t>(right) > std::numeric_limits<uint32_t>::max() / left.len) {
        throw OverflowException(std::format("The result of repeat({} bytes, {}) exceeds the "
                                            "maximum string length of {} bytes.",
            left.len, right, std::numeric_limits<uint32_t>::max()));
    }
    result.len = left.len * static_cast<uint32_t>(right);
    if (result.len <= string_t::SHORT_STR_LENGTH) {
        repeatStr((char*)result.prefix, left.getAsString(), right);
    } else {
        StringVector::reserveString(&resultValueVector, result, result.len);
        auto buffer = reinterpret_cast<char*>(result.overflowPtr);
        repeatStr(buffer, left.getAsString(), right);
        memcpy(result.prefix, buffer, string_t::PREFIX_LENGTH);
    }
}

void Reverse::operation(string_t& input, string_t& result, ValueVector& resultValueVector) {
    bool isAscii = true;
    std::string inputStr = input.getAsString();
    for (uint32_t i = 0; i < input.len; i++) {
        if (inputStr[i] & 0x80) {
            isAscii = false;
            break;
        }
    }
    if (isAscii) {
        BaseStrOperation::operation(input, result, resultValueVector, reverseStr);
    } else {
        result.len = input.len;
        if (result.len > string_t::SHORT_STR_LENGTH) {
            StringVector::reserveString(&resultValueVector, result, input.len);
        }
        auto resultBuffer = result.len <= string_t::SHORT_STR_LENGTH ?
                                reinterpret_cast<char*>(result.prefix) :
                                reinterpret_cast<char*>(result.overflowPtr);
        utf8proc::utf8proc_grapheme_callback(inputStr.c_str(), input.len,
            [&](size_t start, size_t end) {
                memcpy(resultBuffer + input.len - end, input.getData() + start, end - start);
                return true;
            });
        if (result.len > string_t::SHORT_STR_LENGTH) {
            memcpy(result.prefix, resultBuffer, string_t::PREFIX_LENGTH);
        }
    }
}

function_set ArrayExtractFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryExecFunction<string_t, int64_t, string_t, ArrayExtract>));
    return functionSet;
}

void ConcatFunction::execFunc(const std::vector<std::shared_ptr<common::ValueVector>>& parameters,
    const std::vector<common::SelectionVector*>& parameterSelVectors, common::ValueVector& result,
    common::SelectionVector* resultSelVector, void* /*dataPtr*/) {
    result.resetAuxiliaryBuffer();
    for (auto selectedPos = 0u; selectedPos < resultSelVector->getSelSize(); ++selectedPos) {
        auto pos = (*resultSelVector)[selectedPos];
        auto strLen = 0u;
        for (auto i = 0u; i < parameters.size(); i++) {
            const auto& parameter = *parameters[i];
            const auto& parameterSelVector = parameterSelVectors[i];
            auto paramPos = (*parameterSelVector)[parameter.state->isFlat() ? 0 : selectedPos];
            if (!parameter.isNull(paramPos)) {
                strLen += parameter.getValue<string_t>(paramPos).len;
            }
        }
        auto& resultStr = result.getValue<string_t>(pos);
        StringVector::reserveString(&result, resultStr, strLen);
        auto dstData = strLen <= string_t::SHORT_STR_LENGTH ?
                           resultStr.prefix :
                           reinterpret_cast<uint8_t*>(resultStr.overflowPtr);
        for (auto i = 0u; i < parameters.size(); i++) {
            const auto& parameter = *parameters[i];
            const auto& parameterSelVector = parameterSelVectors[i];
            auto paramPos = (*parameterSelVector)[parameter.state->isFlat() ? 0 : selectedPos];
            if (!parameter.isNull(paramPos)) {
                auto srcStr = parameter.getValue<string_t>(paramPos);
                memcpy(dstData, srcStr.getData(), srcStr.len);
                dstData += srcStr.len;
            }
        }
        if (strLen > string_t::SHORT_STR_LENGTH) {
            memcpy(resultStr.prefix, resultStr.getData(), string_t::PREFIX_LENGTH);
        }
    }
}

void StringConcat::operation(string_t& left, string_t& right, string_t& result,
    ValueVector& resultValueVector) {
    auto len = left.len + right.len;
    StringVector::reserveString(&resultValueVector, result, len);
    auto dstData = string_t::isShortString(len) ? result.prefix :
                                                  reinterpret_cast<uint8_t*>(result.overflowPtr);
    memcpy(dstData, left.getData(), left.len);
    memcpy(dstData + left.len, right.getData(), right.len);
    if (!string_t::isShortString(len)) {
        memcpy(result.prefix, dstData, string_t::PREFIX_LENGTH);
    }
}

function_set ConcatFunction::getFunctionSet() {
    function_set functionSet;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING}, LogicalTypeID::STRING, execFunc);
    function->isVarLength = true;
    functionSet.emplace_back(std::move(function));
    return functionSet;
}

// A string predicate with an operand that is not a STRING is NULL.
static void nonStringOperandExecFunc(const std::vector<std::shared_ptr<ValueVector>>& /*params*/,
    const std::vector<SelectionVector*>& /*paramSelVectors*/, ValueVector& result,
    SelectionVector* resultSelVector, void* /*dataPtr*/) {
    for (auto i = 0u; i < resultSelVector->getSelSize(); i++) {
        result.setNull((*resultSelVector)[i], true);
    }
}

// The operands are not cast: their values are never read. An untyped NULL has type ANY and is
// bound as a STRING, since a vector cannot have type ANY.
static std::unique_ptr<FunctionBindData> nonStringOperandBindFunc(
    const ScalarBindFuncInput& input) {
    logical_type_vec_t paramTypes;
    for (auto& argument : input.arguments) {
        const auto& type = argument->getDataType();
        paramTypes.push_back(
            type.getLogicalTypeID() == LogicalTypeID::ANY ? LogicalType::STRING() : type.copy());
    }
    return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::BOOL());
}

// STARTS WITH, ENDS WITH and CONTAINS compare STRINGs only. As in Neo4j, any other operand makes
// the predicate NULL instead of being cast to STRING (cntSafety/RiaGraph#216). The (ANY, ANY)
// overload costs less than a cast to STRING and more than a STRING operand, so it is chosen
// exactly when an operand has a type other than STRING; NULL and a parameter of unknown type (ANY)
// still bind to the STRING overload.
template<typename OP>
static function_set getStringPredicateFunctionSet(const char* name) {
    function_set functionSet;
    functionSet.emplace_back(std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
        LogicalTypeID::BOOL, ScalarFunction::BinaryExecFunction<string_t, string_t, uint8_t, OP>,
        ScalarFunction::BinarySelectFunction<string_t, string_t, OP>));
    auto nonString = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::ANY, LogicalTypeID::ANY}, LogicalTypeID::BOOL,
        nonStringOperandExecFunc);
    nonString->bindFunc = nonStringOperandBindFunc;
    functionSet.emplace_back(std::move(nonString));
    return functionSet;
}

function_set ContainsFunction::getFunctionSet() {
    return getStringPredicateFunctionSet<Contains>(name);
}

function_set EndsWithFunction::getFunctionSet() {
    return getStringPredicateFunctionSet<EndsWith>(name);
}

function_set LeftFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryStringExecFunction<string_t, int64_t, string_t, Left>));
    return functionSet;
}

function_set LpadFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64,
            LogicalTypeID::STRING},
        LogicalTypeID::STRING,
        ScalarFunction::TernaryStringExecFunction<string_t, int64_t, string_t, string_t, Lpad>));
    return functionSet;
}

function_set RepeatFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryStringExecFunction<string_t, int64_t, string_t, Repeat>));
    return functionSet;
}

struct Replace {
    static void operation(string_t& input, string_t& source, string_t& target, string_t& result,
        ValueVector& resultValueVector) {
        if (source.len == 0) {
            StringVector::addString(&resultValueVector, result, input);
            return;
        }

        auto inputStr = input.getAsString();
        auto sourceStr = source.getAsString();
        auto targetStr = target.getAsString();
        std::string resultStr;
        resultStr.reserve(inputStr.length());

        size_t start = 0;
        while (true) {
            auto pos = inputStr.find(sourceStr, start);
            if (pos == std::string::npos) {
                resultStr.append(inputStr, start, std::string::npos);
                break;
            }
            resultStr.append(inputStr, start, pos - start);
            resultStr.append(targetStr);
            start = pos + sourceStr.length();
        }
        StringVector::addString(&resultValueVector, result, resultStr.data(), resultStr.length());
    }
};

function_set ReplaceFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
            LogicalTypeID::STRING},
        LogicalTypeID::STRING,
        ScalarFunction::TernaryStringExecFunction<string_t, string_t, string_t, string_t,
            Replace>));
    return functionSet;
}

function_set RightFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryStringExecFunction<string_t, int64_t, string_t, Right>));
    return functionSet;
}

function_set RpadFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64,
            LogicalTypeID::STRING},
        LogicalTypeID::STRING,
        ScalarFunction::TernaryStringExecFunction<string_t, int64_t, string_t, string_t, Rpad>));
    return functionSet;
}

function_set StartsWithFunction::getFunctionSet() {
    return getStringPredicateFunctionSet<StartsWith>(name);
}

function_set SubStrFunction::getFunctionSet() {
    function_set functionSet;
    functionSet.emplace_back(make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64,
            LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::TernaryStringExecFunction<string_t, int64_t, int64_t, string_t, SubStr>));
    return functionSet;
}

template<LogicalTypeID RESULT_TYPE_ID>
static std::unique_ptr<FunctionBindData> regexpBindFunc(const ScalarBindFuncInput& /*input*/) {
    return std::make_unique<RegexpBindData>(logical_type_vec_t{}, LogicalType(RESULT_TYPE_ID));
}

static std::unique_ptr<FunctionBindData> regexpListBindFunc(const ScalarBindFuncInput& /*input*/) {
    return std::make_unique<RegexpBindData>(logical_type_vec_t{},
        LogicalType::LIST(LogicalType::STRING()));
}

function_set RegexpMatchesFunction::getFunctionSet() {
    function_set functionSet;
    auto func = make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
        LogicalTypeID::BOOL,
        ScalarFunction::BinaryExecWithBindData<string_t, string_t, uint8_t, RegexpMatches>,
        ScalarFunction::BinarySelectWithBindData<string_t, string_t, RegexpMatches>);
    func->bindFunc = regexpBindFunc<LogicalTypeID::BOOL>;
    functionSet.emplace_back(std::move(func));
    return functionSet;
}

function_set RegexpExtractFunction::getFunctionSet() {
    function_set functionSet;
    auto func = make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryExecWithBindData<string_t, string_t, string_t, RegexpExtract>);
    func->bindFunc = regexpBindFunc<LogicalTypeID::STRING>;
    functionSet.emplace_back(std::move(func));
    func = make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
            LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::TernaryRegexExecFunction<string_t, string_t, int64_t, string_t,
            RegexpExtract>);
    func->bindFunc = regexpBindFunc<LogicalTypeID::STRING>;
    functionSet.emplace_back(std::move(func));
    return functionSet;
}

function_set RegexpExtractAllFunction::getFunctionSet() {
    function_set functionSet;
    std::unique_ptr<ScalarFunction> func;
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
        LogicalTypeID::LIST,
        ScalarFunction::BinaryExecWithBindData<string_t, string_t, list_entry_t, RegexpExtractAll>);
    func->bindFunc = regexpListBindFunc;
    functionSet.emplace_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING,
            LogicalTypeID::INT64},
        LogicalTypeID::LIST,
        ScalarFunction::TernaryRegexExecFunction<string_t, string_t, int64_t, list_entry_t,
            RegexpExtractAll>);
    func->bindFunc = regexpListBindFunc;
    functionSet.emplace_back(std::move(func));
    return functionSet;
}

function_set RegexpSplitToArrayFunction::getFunctionSet() {
    function_set functionSet;
    auto func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::STRING},
        LogicalTypeID::LIST,
        ScalarFunction::BinaryExecWithBindData<string_t, string_t, list_entry_t,
            RegexpSplitToArray>);
    func->bindFunc = regexpListBindFunc;
    functionSet.emplace_back(std::move(func));
    return functionSet;
}

} // namespace function
} // namespace riag

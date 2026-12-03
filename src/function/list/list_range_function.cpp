#include <limits>
#include <type_traits>

#include "common/exception/overflow.h"
#include "common/exception/runtime.h"
#include "common/type_utils.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace riag::common;

namespace riag {
namespace function {

// Unsigned counterpart of an integer type: holds the distance between any two of its values.
// int128_t has no std::make_unsigned, so the 128-bit types map to uint128_t by hand.
template<typename T>
struct RangeUnsigned {
    using type = std::make_unsigned_t<T>;
};
template<>
struct RangeUnsigned<int128_t> {
    using type = uint128_t;
};
template<>
struct RangeUnsigned<uint128_t> {
    using type = uint128_t;
};

struct Range {
    // range function:
    // - include end
    // - when start = end: there is only one element in result list
    // - when end - start are of opposite sign of step, the result will be empty
    // - default step = 1
    template<typename T>
    static void operation(T& end, list_entry_t& result, ValueVector& endVector,
        ValueVector& resultVector) {
        T step = 1;
        T start = 0;
        operation(start, end, step, result, endVector, resultVector);
    }

    template<typename T>
    static void operation(T& start, T& end, list_entry_t& result, ValueVector& leftVector,
        ValueVector& /*rightVector*/, ValueVector& resultVector) {
        T step = 1;
        operation(start, end, step, result, leftVector, resultVector);
    }

    // hi - lo for lo <= hi, computed in the unsigned counterpart of T. The true distance always
    // fits there, while hi - lo in T itself wraps for unsigned T (no "negative" result to test)
    // and overflows for signed T across the full range.
    template<typename T>
    static typename RangeUnsigned<T>::type distance(const T& lo, const T& hi) {
        using U = typename RangeUnsigned<T>::type;
        if constexpr (std::is_same_v<U, uint128_t>) {
            // Two's-complement subtraction on the raw words: the checked operator- of
            // int128_t/uint128_t would throw where the bit patterns compare the other way round.
            const auto hiHigh = static_cast<uint64_t>(hi.high);
            const auto loHigh = static_cast<uint64_t>(lo.high);
            return uint128_t{hi.low - lo.low, hiHigh - loHigh - (hi.low < lo.low ? 1 : 0)};
        } else {
            return static_cast<U>(static_cast<U>(hi) - static_cast<U>(lo));
        }
    }

    template<typename T>
    static void operation(T& start, T& end, T& step, list_entry_t& result,
        ValueVector& /*inputVector*/, ValueVector& resultVector) {
        if (step == 0) {
            throw RuntimeException("Step of range cannot be 0.");
        }
        const T zero = 0;
        const bool ascending = step > zero;
        // Compare before subtracting: for unsigned T, end - start never goes negative.
        if (ascending ? start > end : start < end) {
            result = ListVector::addList(&resultVector, 0);
            return;
        }
        // start, start + step, start + 2step, ..., end: numSteps + 1 elements.
        const auto span = ascending ? distance(start, end) : distance(end, start);
        const auto stepSize = ascending ? distance(zero, step) : distance(step, zero);
        const auto numSteps = span / stepSize;
        // list_entry_t keeps its size in 32 bits: validate the element count before anything is
        // allocated or written.
        constexpr uint64_t maxNumSteps = std::numeric_limits<list_size_t>::max() - 1;
        bool tooLong = false;
        uint64_t size = 0;
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(numSteps)>, uint128_t>) {
            tooLong = numSteps > uint128_t(maxNumSteps);
            size = tooLong ? 0 : static_cast<uint64_t>(numSteps) + 1;
        } else {
            tooLong = static_cast<uint64_t>(numSteps) > maxNumSteps;
            size = static_cast<uint64_t>(numSteps) + 1;
        }
        if (tooLong) {
            throw OverflowException(
                std::format("The result of range() exceeds the maximum list length of {} elements.",
                    std::numeric_limits<list_size_t>::max()));
        }

        result = ListVector::addList(&resultVector, size);
        auto resultDataVector = ListVector::getDataVector(&resultVector);
        T number = start;
        for (uint64_t i = 0; i < size; i++) {
            // Step only between elements: one step past end can overflow T.
            if (i > 0) {
                number += step;
            }
            resultDataVector->setValue(result.offset + i, number);
        }
    }
};

static scalar_func_exec_t getBinaryExecFunc(const LogicalType& type) {
    scalar_func_exec_t execFunc;
    TypeUtils::visit(
        type,
        [&execFunc]<IntegerTypes T>(T) {
            execFunc = ScalarFunction::BinaryExecListStructFunction<T, T, list_entry_t, Range>;
        },
        [](auto) { UNREACHABLE_CODE; });
    return execFunc;
}

static scalar_func_exec_t getTernaryExecFunc(const LogicalType& type) {
    scalar_func_exec_t execFunc;
    TypeUtils::visit(
        type,
        [&execFunc]<IntegerTypes T>(T) {
            execFunc = ScalarFunction::TernaryExecListStructFunction<T, T, T, list_entry_t, Range>;
        },
        [](auto) { UNREACHABLE_CODE; });
    return execFunc;
}

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    auto type = LogicalType(input.definition->parameterTypeIDs[0]);
    auto resultType = LogicalType::LIST(type.copy());
    auto bindData = std::make_unique<FunctionBindData>(std::move(resultType));
    for (auto& _ : input.arguments) {
        (void)_;
        bindData->paramTypes.push_back(type.copy());
    }
    return bindData;
}

function_set ListRangeFunction::getFunctionSet() {
    function_set result;
    std::unique_ptr<ScalarFunction> func;
    for (auto typeID : LogicalTypeUtils::getIntegerTypeIDs()) {
        // start, end
        func = std::make_unique<ScalarFunction>(name, std::vector<LogicalTypeID>{typeID, typeID},
            LogicalTypeID::LIST, getBinaryExecFunc(LogicalType{typeID}));
        func->bindFunc = bindFunc;
        result.push_back(std::move(func));
        // start, end, step
        func = std::make_unique<ScalarFunction>(name,
            std::vector<LogicalTypeID>{typeID, typeID, typeID}, LogicalTypeID::LIST,
            getTernaryExecFunc(LogicalType{typeID}));
        func->bindFunc = bindFunc;
        result.push_back(std::move(func));
    }
    return result;
}

} // namespace function
} // namespace riag

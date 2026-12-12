#include "common/arch.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/signals.h"
#include <cstdio>
#include <stdexcept>

#if defined(ARCH_X86_64)
#define Crash() __asm__ __volatile__("int $3")
#elif defined(ARCH_ARM64)
#define Crash() __asm__ __volatile__("brk 0")
#else
#define Crash() __builtin_trap()
#endif

void assert_fail_impl() {
    Core::Signals::Instance()->RemoveHandlers();
    Crash();
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    std::abort();
}

void assert_fail_debug_msg(const char* msg) {
    LOG_CRITICAL(Debug, "Assertion Failed!\n{}", msg);
    if (std::FILE* f = std::fopen("rcps4_assert.log", "w")) {
        std::fprintf(f, "Assertion Failed!\n%s\n", msg);
        std::fclose(f);
    }
    std::fflush(stderr);
    assert_fail_impl();
}

#ifdef BOOST_ASIO_NO_EXCEPTIONS
#include <boost/system/system_error.hpp>
#include <boost/asio/execution/bad_executor.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/execution_context.hpp>

namespace boost {
void throw_exception(std::exception const& e) {
    std::abort();
}
void throw_exception(std::exception const& e, boost::source_location const& loc) {
    std::abort();
}
namespace asio::detail {
template <typename Exception>
void throw_exception(const Exception& e) {
    std::abort();
}

template void throw_exception<boost::system::system_error>(const boost::system::system_error&);
template void throw_exception<boost::asio::execution::bad_executor>(const boost::asio::execution::bad_executor&);
template void throw_exception<boost::asio::invalid_service_owner>(const boost::asio::invalid_service_owner&);
template void throw_exception<boost::asio::service_already_exists>(const boost::asio::service_already_exists&);
}
}
#endif

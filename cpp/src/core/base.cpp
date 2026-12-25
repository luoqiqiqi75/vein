#include "ve/core/base.h"

#if defined(__clang__) && defined(__has_include)
#if __has_include(<cxxabi.h>)
#define PRIVATE_HAS_CXXABI
#endif
#elif defined(__GLIBCXX__) || defined(__GLIBCPP__)
#define PRIVATE_HAS_CXXABI
#endif

#ifdef PRIVATE_HAS_CXXABI
#include <cxxabi.h>
#include <cstdlib>
#include <cstddef>
#endif

namespace ve {

namespace basic {
std::string _t_demangle(const char *type_name)
{
#ifdef PRIVATE_HAS_CXXABI
    int status = 0;
    std::size_t size = 0;
    const char* demangle_name = abi::__cxa_demangle(type_name, NULL, &size, &status);
#else
    const char* demangle_name = type_name;
#endif
    std::string s(demangle_name);
#ifdef PRIVATE_HAS_CXXABI
    std::free((void*)demangle_name);
#endif
    return s;
}
}

}

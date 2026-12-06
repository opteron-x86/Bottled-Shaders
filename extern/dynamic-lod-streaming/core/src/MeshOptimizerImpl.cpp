// Thin translation unit compiling vendored MIT meshoptimizer's simplifier.cpp cleanly
// under strict warning settings (-Wall -Wextra -Wpedantic -Wconversion -Werror and /W4 /WX),
// automatically picked up by both CMakeLists.txt and tools/build_local_mo2.py's core/src/*.cpp glob.

#if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#    pragma GCC diagnostic push
#    pragma GCC diagnostic ignored "-Wall"
#    pragma GCC diagnostic ignored "-Wextra"
#    pragma GCC diagnostic ignored "-Wpedantic"
#    pragma GCC diagnostic ignored "-Wconversion"
#    pragma GCC diagnostic ignored "-Wsign-conversion"
#    pragma GCC diagnostic ignored "-Wshadow"
#elif defined(_MSC_VER)
#    pragma warning(push, 0)
#endif

#include "../third_party/meshoptimizer/simplifier.cpp"

#if defined(__clang__)
#    pragma clang diagnostic pop
#elif defined(__GNUC__)
#    pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#    pragma warning(pop)
#endif

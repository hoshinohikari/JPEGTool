#include <Eigen/Core>

#if !defined(__AVX2__)
#error "JPEGTool requires MSVC /arch:AVX2 for the Eigen core target."
#endif

#if !defined(EIGEN_VECTORIZE_AVX2)
#error "Eigen AVX2 vectorization is not enabled for the core target."
#endif

#if !defined(_OPENMP)
#error "JPEGTool requires OpenMP support for Eigen's parallel operations."
#endif

namespace jpegtool::detail {

void verify_build_configuration() noexcept {}

}  // namespace jpegtool::detail

#include "win64/runtime/desktop_services.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

namespace transmute::win64 {
namespace {
using Vector=std::array<double,4>;
using Matrix=std::array<Vector,4>; // Column-major OpenGL layout.

Vector multiply(const Matrix& matrix,const Vector& v) {
    Vector out{};
    for (unsigned i=0;i<4;++i)
        for (unsigned j=0;j<4;++j) out[i]+=matrix[j][i]*v[j];
    return out;
}

// Solve M x = v using partial pivoting. Singular projections fail without
// touching any of the guest's output parameters.
bool solve(const Matrix& matrix,Vector& v) {
    Matrix row{};
    for (unsigned i=0;i<4;++i)
        for (unsigned j=0;j<4;++j) row[i][j]=matrix[j][i];
    for (unsigned col=0;col<4;++col) {
        unsigned pivot=col;
        for (unsigned i=col+1;i<4;++i)
            if (std::abs(row[i][col])>std::abs(row[pivot][col])) pivot=i;
        std::swap(row[col],row[pivot]);
        std::swap(v[col],v[pivot]);
        const auto scale=row[col][col];
        if (!scale || !std::isfinite(scale)) return false;
        for (unsigned j=col;j<4;++j) row[col][j]/=scale;
        v[col]/=scale;
        for (unsigned i=0;i<4;++i) {
            if (i==col) continue;
            const auto factor=row[i][col];
            for (unsigned j=col;j<4;++j) row[i][j]-=factor*row[col][j];
            v[i]-=factor*v[col];
        }
    }
    return true;
}

Va project(Call& c,bool inverse) {
    Vector v{c.fp<double>(0),c.fp<double>(1),c.fp<double>(2),1};
    for (unsigned i=3;i<9;++i) if (!c.arg(i)) return 0;
    const auto model=c.memory.read<Matrix>(c.arg(3)), projection=c.memory.read<Matrix>(c.arg(4));
    const auto view=c.memory.read<std::array<std::int32_t,4>>(c.arg(5));
    if (inverse) {
        if (!view[2] || !view[3]) return 0;
        for (unsigned i=0;i<2;++i) v[i]=2*(v[i]-view[i])/view[i+2]-1;
        v[2]=2*v[2]-1;
        if (!solve(projection,v) || !solve(model,v)) return 0;
    } else {
        v=multiply(projection,multiply(model,v));
    }
    if (!v[3] || !std::isfinite(v[3])) return 0;
    for (unsigned i=0;i<3;++i) v[i]/=v[3];
    if (!inverse) {
        for (unsigned i=0;i<2;++i) v[i]=view[i]+(v[i]+1)*0.5*view[i+2];
        v[2]=(v[2]+1)*0.5;
    }
    for (unsigned i=0;i<3;++i) c.memory.write(c.arg(6+i),v[i]);
    return 1;
}
} // namespace

std::string_view DesktopServices::owner(std::string_view name) {
    if (name=="gluProject" || name=="gluUnProject") return "glu32.dll";
    if (name=="wglGetCurrentContext" || name=="wglGetCurrentDC" || name=="wglMakeCurrent" ||
        name=="wglGetProcAddress" || name=="glGetString") return "opengl32.dll";
    if (name=="AVIFileInit" || name=="AVIFileExit" || name=="AVIFileOpenA" || name=="AVIFileOpenW")
        return "avifil32.dll";
    if (name=="capGetDriverDescriptionA" || name=="capGetDriverDescriptionW") return "avicap32.dll";
    if (name=="AcquireCredentialsHandleA" || name=="AcquireCredentialsHandleW") return "secur32.dll";
    if (name=="omp_get_num_threads" || name=="omp_get_max_threads" || name=="omp_get_num_procs" ||
        name=="omp_get_thread_num" || name=="omp_get_wtime" || name=="omp_in_parallel") return "vcomp120.dll";
    return {};
}

std::optional<Va> DesktopServices::dispatch(std::string_view name,Call& c) {
    const auto library=owner(name);
    if (library.empty()) return std::nullopt;
    if (library=="glu32.dll") return project(c,name=="gluUnProject");
    if (library=="opengl32.dll") {
        // No WGL context is bound. Never return Darwin GL function addresses.
        if (name=="wglMakeCurrent") {
            if (!c.arg(1)) return 1;
            c.error(6);
        }
        return 0;
    }
    if (library=="secur32.dll") return 0x80090305u; // SEC_E_SECPKG_NOT_FOUND
    if (library=="avicap32.dll") return 0;
    if (library=="avifil32.dll") {
        if (name=="AVIFileInit") { ++avi_users_; return 0; }
        if (name=="AVIFileExit") {
            auto n=avi_users_.load();
            while (n && !avi_users_.compare_exchange_weak(n,n-1)) {}
            return 0;
        }
        if (!c.arg(0)) return 0x80070057u;
        c.memory.write<Va>(c.arg(0),0);
        return avi_users_.load() ? 0x80044065u : 0x800401f0u; // AVIERR_UNSUPPORTED or uninitialized.
    }
    // Only serial OpenMP regions are currently supported. The number of
    // virtual processors and the size of the active team are distinct.
    if (name=="omp_get_num_threads" || name=="omp_get_max_threads") return 1;
    if (name=="omp_get_num_procs") return 8;
    if (name=="omp_get_wtime")
        c.return_float(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
    return 0;
}
} // namespace transmute::win64

#pragma once
#include "ds4_iq.cuh"
namespace maya::ds4::gguf::q6tile {
constexpr int type = -610;
#if defined(MAYA_USE_HIP) || defined(MAYA_USE_SYCL) || defined(MAYA_GPU_PORTABLE)
inline bool pack(unsigned char*, int, int, cudaStream_t) { return false; }
inline bool mv(const iq::MvJob*, int, cudaStream_t) { return false; }
inline bool rows(const unsigned char*, int, int, uint16_t*, cudaStream_t) { return false; }
#else
bool pack(unsigned char*,int,int,cudaStream_t);
bool mv(const iq::MvJob*,int,cudaStream_t);
bool rows(const unsigned char*,int,int,uint16_t*,cudaStream_t);
#endif
}

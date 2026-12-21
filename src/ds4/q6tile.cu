#include <vector>
#include "q6tile.cuh"
#include <cuda_runtime.h>
#include <cuda_fp16.h>
#include <algorithm>
#include <cstdio>
#include <atomic>
#include <cstring>
namespace maya::ds4::gguf::q6tile {
struct Batch {iq::MvJob job[8];};
// All 210 bytes per Q6_K block preserved. Each lane gets 32 sequential signed 6-bit weights.
__global__ void rearrange(const unsigned char* w, unsigned* base, int n) {
 unsigned* p=base+size_t(blockIdx.y)*n/8*210/4;
 w+=size_t(blockIdx.y)*n/8*210;
 int i=blockIdx.x*blockDim.x+threadIdx.x;
 if(i>=n)return;
 int b=i/8,half=(i%8)/4,qt=i%4;
 auto src=w+b*210;
 unsigned pack[6]={};
 #pragma unroll
 for(int j=0;j<32;j++){
    unsigned q=((src[64*half+32*(qt&1)+j]>>(4*(qt>>1)))&15) | (((src[128+32*half+j]>>(2*qt))&3)<<4);
    q^=32;
    int ix=(j/4)%4,sh=8*(j%4);
    pack[ix]|=(q&15)<<(sh+(j/16)*4);
    pack[4+ix/2]|=(q>>4)<<(sh+2*((j/4)%2+2*(j/16)));
 }
 #pragma unroll
 for(int c=0;c<6;c++)p[c*n+i]=pack[c];
 reinterpret_cast<unsigned short*>(p+6*n)[i]=*reinterpret_cast<const unsigned short*>(src+192+(i%8)*2);
 if(!(i&7))reinterpret_cast<unsigned short*>(p+6*n)[n+b]=*reinterpret_cast<const unsigned short*>(src+208);
}
__device__ __forceinline__ int expand4(unsigned a,unsigned b,int j){
    unsigned v=((a>>(j>=4?4:0))&0x0f0f0f0fu)|(((b>>((j%2+(j>=4?2:0))*2))&0x03030303u)<<4);
    return (int)(v|((v&0x20202020u)*6u));
}
template<int C,int R>
__global__ void __launch_bounds__(128,4) packed_mv(Batch jobs){
 const iq::MvJob b=jobs.job[blockIdx.y];
 int offset=blockIdx.z*8;
 if(offset>=b.ncol)return;
 int row=(blockIdx.x*4+threadIdx.x/32)*R;
 if(row>=b.n)return;
 int lane=threadIdx.x&31;
 int ns=b.k/32, n=ns*128;
 const auto* p=reinterpret_cast<const unsigned*>(b.w+(size_t)(row&~127)*b.ld);
 auto scales=reinterpret_cast<const unsigned short*>(p+6*n);
 auto d=reinterpret_cast<const __half*>(scales+n);
 float acc[R][C]={};
 #pragma unroll 1
 for(int k=lane;k<ns;k+=32){
   #pragma unroll
   for(int r=0;r<R;r++){
    int i=((row&127)+r)*ns+k;
    int w[8];
    #pragma unroll
    for(int j=0;j<8;j++)w[j]=expand4(p[(j&3)*n+i],p[(4+((j&3)>>1))*n+i],j);
    int sc=scales[i],s0=(signed char)(sc&255),s1=(signed char)(sc>>8);
    float scale=__half2float(d[i>>3]);
    #pragma unroll
    for(int j=0;j<C;j++)if(j+offset<b.ncol){
      auto x=(const int4*)(b.xq+32*((j+offset)*ns+k));
      int4 xa=x[0],xb=x[1];
      int lo=__dp4a(w[0],xa.x,0),hi=__dp4a(w[4],xb.x,0);
      lo=__dp4a(w[1],xa.y,lo);hi=__dp4a(w[5],xb.y,hi);
      lo=__dp4a(w[2],xa.z,lo);hi=__dp4a(w[6],xb.z,hi);
      lo=__dp4a(w[3],xa.w,lo);hi=__dp4a(w[7],xb.w,hi);
      acc[r][j]=fmaf(b.xd[(j+offset)*ns+k],__fmul_rn(scale,float(s0*lo+s1*hi)),acc[r][j]);
    }
   }
 }
 #pragma unroll
 for(int r=0;r<R;r++){
  #pragma unroll
  for(int c=0;c<C;c++){
    float x=acc[r][c];
    #pragma unroll
    for(int j=16;j;j>>=1)x+=__shfl_xor_sync(0xffffffff,x,j);
    if(lane==0 && c+offset<b.ncol)b.y[(c+offset)*b.ycs+row+r]=b.alpha*x+(b.bias?b.bias[row+r]:0.0f);
  }
 }
}

__global__ void tohalf(const uint8_t* w, int k, __half* y) {
 const int n=(k/32)*128;
 const auto* p=(const unsigned*)(w+size_t(blockIdx.y)*(n/8)*210);
 int i=blockIdx.x*blockDim.x+threadIdx.x;
 if(i>=n)return;
 auto sc=(const unsigned short*)(p+6*n);
 int v=sc[i];
 float d=__half2float(((const __half*)(sc+n))[i>>3]);
 float dl=__fmul_rn(d,(signed char)(v&255)),dh=__fmul_rn(d,(signed char)(v>>8));
 int4* dst=(int4*)(y+size_t(blockIdx.y)*128*k+i*32);
 #pragma unroll
 for(int j=0;j<4;j++){
   union {int4 vals; __half_raw h[8];} t;
   #pragma unroll
   for(int b=0;b<2;b++){
      int m=j*2+b;
      int q=expand4(p[(m&3)*n+i],p[(4+((m&3)>>1))*n+i],m);
      #pragma unroll
      for(int lane=0;lane<4;lane++){
         t.h[b*4+lane].x=__half_as_ushort(__float2half_rn(__fmul_rn(j<2?dl:dh,(float)(signed char)(q>>(8*lane)))));
      }
   }
   dst[j]=t.vals;
 }
}
bool rows(const uint8_t* w,int k,int n,uint16_t* dst,cudaStream_t s){
 if(k<=0 || (k%256) || n<=0 || (n%128) || (uintptr_t(dst)&15))return false;
 tohalf<<<dim3((k/32*128+127)/128,n/128),128,0,s>>>(w,k,(__half*)dst);
 return cudaGetLastError()==cudaSuccess;
}
bool mv(const iq::MvJob* v,int count,cudaStream_t s){
 Batch jobs{};
 int n=0,c=0;
 if(count<1 || count>8)return false;
 for(int i=0;i<count;i++){
  const auto &b=v[i];
  if(b.type!=type || !b.w || b.n<128 || b.n%128 || b.k<=0 || b.k%256 || b.ncol<1 || b.ncol>16 ||
     b.ld!=size_t(b.k/256)*210 || (uintptr_t(b.xq)&15)) return false;
  jobs.job[i]=b;
  c=std::max(b.ncol,c);n=std::max(b.n,n);
 }
 #define GO(C,R) packed_mv<C,R><<<dim3((n+4*R-1)/(4*R),count,(c+7)/8),128,0,s>>>(jobs)
 switch(c){
 case 1: GO(1,1);break;
 case 2: GO(2,1);break;
 case 3: GO(3,1);break;
 case 4: GO(4,2);break;
 case 5: GO(5,2);break;
 case 6: GO(6,2);break;
 default: GO(8,2);break;
 }
 #undef GO
 return cudaGetLastError()==cudaSuccess;
}

bool pack(uint8_t* raw,int k,int n,cudaStream_t s) {
 if(k<=0 || k%256 || n<=0 || n%128 || !raw)return false;
 const size_t ld=size_t(k/256)*210;
 const int chunk=std::min(n,2048);
 const size_t scratch=ld*chunk, test=size_t(128)*k*2;
 uint8_t* tmp=nullptr;
 if(cudaMalloc(&tmp,scratch+2*test)!=cudaSuccess)return false;
 bool ok=true;
 for(int j=0;j<n && ok;j+=chunk){
   int nr=std::min(n-j,chunk);
   uint8_t* r=raw+ld*j;
   rearrange<<<dim3(k/32,nr/128),128,0,s>>>(r,(unsigned*)tmp,k/32*128);
   ok=cudaGetLastError()==cudaSuccess;
   if(j==0 && ok){
      auto a=(uint16_t*)(tmp+scratch),b=(uint16_t*)(tmp+scratch+test);
      ok=iq::f16_rows(iq::kQ6_K,r,k,128,a,k,s) && rows(tmp,k,128,b,s);
      if(ok){
          std::vector<uint16_t> h(test);
          ok=cudaMemcpyAsync(h.data(),a,2*test,cudaMemcpyDeviceToHost,s)==cudaSuccess &&
             cudaStreamSynchronize(s)==cudaSuccess && std::memcmp(h.data(),h.data()+test/2,test)==0;
      }
   }
   if(ok)ok=cudaMemcpyAsync(r,tmp,ld*nr,cudaMemcpyDeviceToDevice,s)==cudaSuccess;
 }
 if(cudaStreamSynchronize(s)!=cudaSuccess)ok=false;
 if(cudaFree(tmp)!=cudaSuccess)ok=false;
 static std::atomic<int> total{0};
 if(ok&&total.fetch_add(1)%128==0)
    std::fprintf(stderr,"Q6T: %d dense matrices packed; first 128 rows matched FP16, latest %d x %d\n",total.load(),k,n);
 if(!ok)std::fprintf(stderr,"Q6T: pack or validation failed, shape %d x %d\n",k,n);
 return ok;
}
}

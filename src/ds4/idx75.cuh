// SM75 index scores, exact relative to the CUDA scalar path. No change to the cache or selection.
#pragma once
#include "ds4_kernels.cuh"
#include <cuda_fp16.h>
namespace maya::ds4::idx75 {
__device__ __forceinline__ unsigned unpack(unsigned v) {
    // PRMT sign replication from each selector's high bit.
    unsigned sign;
    asm("prmt.b32 %0, %1, %1, %2;" : "=r"(sign):"r"(0x80808080u),"r"(v));
    unsigned u=__byte_perm(0x03020100u,0x0c080604u,v&0x7777u);
    return __vsub4(u^sign,sign);
}
__device__ __forceinline__ void mma(int &a,int &b,unsigned q,unsigned k) {
#if __CUDA_ARCH__ >= 750
    asm("mma.sync.aligned.m8n8k16.row.col.s32.s8.s8.s32 {%0,%1}, {%2}, {%3}, {%0,%1};"
       : "+r"(a),"+r"(b):"r"(q),"r"(k));
#endif
}
__device__ __noinline__ float scalar(const float* q,const float *w,const unsigned char *key){
    float total=0;
    #pragma unroll 1
    for(int h=0;h<32;h++){
        float sum=0;
        #pragma unroll 8
        for(int j=0;j<128;j++){
            unsigned c=key[j>>1]>>(4*(j&1));
            float kv=__half2float(__ushort_as_half(((c&8u)<<12)|((c&7u)<<9)))*16384.f*__uint_as_float(unsigned(key[64+j/32])<<23);
            sum=__fmaf_rn(q[h*128+j],kv,sum);
        }
        total=__fmaf_rn(fmaxf(sum,0.f),w[h],total);
    }
    return total;
}
// One 8-key strip per warp, four 8-head MMAs per 16 columns. Eight independent dots in flight.
template<int NW>
__global__ void __launch_bounds__(NW*32) score(const float* __restrict__ q,const float* __restrict__ w,
    const unsigned char * __restrict__ keys,int n,const int* cand,int cs,int blk,Rows lim,float* __restrict__ dst,long long stride) {
    const int tx=threadIdx.x, lane=tx%32, g=lane/4, u=lane%4, warp=tx/32, t=blockIdx.y;
    constexpr int N=8*NW;
    q+=4096*t; w+=64*t;
    __shared__ unsigned qi[32][36];
    __shared__ int eq[4][32];
    __shared__ float weights[32];
    __shared__ float dot[32][N+2];
    __shared__ int pos[N],unsafe[N];
    if(tx<32)weights[tx]=w[tx];
    if(tx<N){
        int i=N*blockIdx.x+tx, p=i;
        int ln=lim.n[t],lk=lim.k[t];
        if (i>=n) p=-1;
        else if(cand) p=i>=lk*blk ? -1 : cand[t*cs+i/blk]*blk+i%blk;
        pos[tx]=p>=ln?-1:p;
    }
    #pragma unroll
    for(int h=warp;h<32;h+=NW){
        const float4 v=((const float4*)q)[h*32+lane];
        float vmax=fmaxf(fmaxf(fabsf(v.x),fabsf(v.y)),fmaxf(fabsf(v.z),fabsf(v.w)));
        #pragma unroll
        for(int delta=1;delta<=4;delta<<=1) vmax=fmaxf(vmax,__shfl_xor_sync(0xffffffff,vmax,delta));
        int e=vmax==0?0:int(__float_as_uint(vmax)>>23)-130;
        float inv=__int_as_float((127-max(-48,min(e,48)))<<23);
        float a=v.x*inv,b=v.y*inv,c=v.z*inv,d=v.w*inv;
        int x=__float2int_rn(a), y=__float2int_rn(b), z=__float2int_rn(c), r=__float2int_rn(d);
        qi[h][lane]=(x&255)|((y&255)<<8)|((z&255)<<16)|(unsigned(r)<<24);
        bool ok=e>=-48 && e<=48 && a==float(x) && b==float(y) && c==float(z) && d==float(r);
        unsigned bad=__ballot_sync(0xffffffff,!ok);
        if(lane%8==0)eq[lane>>3][h]=(bad & (255u<<lane))?256:e;
    }
    __syncthreads();
    int k0=warp*8+u*2;
    int p=pos[warp*8+g];
    const unsigned *key=(const unsigned*)(keys+80ull*max(0,p));
    unsigned raw=key[16];
    int s0=__shfl_sync(0xffffffff,raw,u*8),s1=__shfl_sync(0xffffffff,raw,u*8+4);
    float a[4]={},b[4]={};
    int lo[4]={128,128,128,128},hi[4]={-128,-128,-128,-128};
    bool flag=false;
    #pragma unroll
    for(int j=0;j<4;j++){
        unsigned cw=key[j*4+u];
        unsigned sh=16*(u&1);
        unsigned v0=unpack(__shfl_sync(0xffffffff,cw,4*g+u/2)>>sh);
        unsigned v1=unpack(__shfl_sync(0xffffffff,cw,4*g+u/2+2)>>sh);
        int ek0=int((s0>>(8*j))&255)-128, ek1=int((s1>>(8*j))&255)-128;
        flag|=ek0< -48||ek0>48||ek1< -48||ek1>48;
        #pragma unroll
        for(int h=0;h<4;h++){
            int row=h*8+g, x=0,y=0;
            mma(x,y,qi[row][8*j+u],v0);
            mma(x,y,qi[row][8*j+u+4],v1);
            int e=eq[j][row], e0=e+ek0, e1=e+ek1;
            lo[h]=min(lo[h],min(e0,e1));
            hi[h]=max(hi[h],max(e0,e1));
            a[h]=__fmaf_rn(float(x),__uint_as_float(unsigned(127+e0)<<23),a[h]);
            b[h]=__fmaf_rn(float(y),__uint_as_float(unsigned(127+e1)<<23),b[h]);
        }
    }
    // All intermediate FP32 accumulations exact when the scale span is <=9:
    // even 16 * 12 * 128 * 2^9 < 2^24. Reject a non-integral query or an extreme exponent.
    #pragma unroll
    for(int h=0;h<4;h++){
        flag|=hi[h]-lo[h]>9 || lo[h]<-96 || hi[h]>96;
        dot[8*h+g][k0]=a[h];
        dot[8*h+g][k0+1]=b[h];
    }
    bool slow=__any_sync(0xffffffff,flag);
    if(lane<8) unsafe[warp*8+lane]=slow;
    __syncthreads();
    int i=blockIdx.x*N+tx;
    if(tx>=N||i>=n)return;
    const int pk=pos[tx];
    float v=0;
    if(pk<0)v=-INFINITY;
    else if(unsafe[tx])v=scalar(q,w,keys+80ull*pk);
    else {
        #pragma unroll
        for(int h=0;h<32;h++)v=__fmaf_rn(fmaxf(dot[h][tx],0.f),weights[h],v);
    }
    dst[t*stride+i]=v;
}
}

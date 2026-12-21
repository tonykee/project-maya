// Packed-path decode after unpack_sel. Full 128-row window, complete tiles only.
// Same row order, FP32 FMA chain, warp reductions, tile rescaling, denominator and finish.
template <int P, int UN, bool FIN>
__global__ void __launch_bounds__(256) attn75_full_kernel(const float* __restrict__ q,
    const uint16_t* __restrict__ win, const uint16_t* __restrict__ ckv, int cap,
    AttnRows ar, const float* __restrict__ sink,int heads,float scale,float* __restrict__ out,Finish fin) {
    pdl_wait();pdl_trigger();
    const int t=blockIdx.y, h=blockIdx.x, tid=threadIdx.x, lane=tid%32, warp=tid/32;
    const int vec=t*heads+h;
    const uint16_t *wb=win+size_t(ar.win0[t])*512, *kb=ckv+size_t(cap)*t*512;
    float qv[16];
    #pragma unroll
    for(int j=0;j<4;j++){
        float4 r=*(const float4*)(q+vec*512+lane*16+j*4);
        qv[4*j]=r.x; qv[4*j+1]=r.y; qv[4*j+2]=r.z; qv[4*j+3]=r.w;
    }
    __shared__ float weights[64],adjust,total;
    float m=-1e30f,den=0.f,y0=0.f,y1=0.f;
    const int rows=128+ar.nsel[t];
    for(int first=0;first<rows;first+=64){
        const uint16_t *p=first<128?wb+first*512:kb+(first-128)*512;
        const uint16_t *d=p+warp*512+lane*16;
        #pragma unroll
        for(int base=0;base<8;base+=P){
            uint4 a[P],b[P];
            #pragma unroll
            for(int j=0;j<P;j++){
                const uint16_t *e=d+4096*(base+j);
                a[j]=*(const uint4*)e;
                b[j]=*(const uint4*)(e+8);
            }
            float s[P]={};
            #pragma unroll
            for(int k=0;k<16;k++){
                #pragma unroll
                for(int j=0;j<P;j++){
                    const uint16_t *v=k<8?(const uint16_t*)&a[j]:(const uint16_t*)&b[j];
                    s[j]=__fmaf_rn(qv[k],bf16f(v[k&7]),s[j]);
                }
            }
            #pragma unroll
            for(int j=0;j<P;j++){
                float z=warp_sum(s[j]);
                if(!lane)weights[warp+8*(base+j)]=z*scale;
            }
        }
        __syncthreads();
        if(!warp){
            float a=weights[lane], b=weights[lane+32];
            float next=fmaxf(m,warp_max(fmaxf(a,b)));
            float x=expf(a-next), y=expf(b-next);
            weights[lane]=x; weights[lane+32]=y;
            float cs=expf(m-next);
            den=__fmaf_rn(den,cs,warp_sum(x+y));
            m=next;
            if(lane==0){adjust=cs;if(first+64==rows)total=den+expf(sink[h]-next);}
        }
        __syncthreads();
        y0=__fmul_rn(y0,adjust); y1=__fmul_rn(y1,adjust);
        const unsigned *vals=(const unsigned*)p+tid;
        #pragma unroll UN
        for(int j=0;j<64;j++){
            const unsigned pair=vals[j*256];
            const float u=weights[j];
            y0=__fmaf_rn(u,bf16f(uint16_t(pair)),y0);
            y1=__fmaf_rn(u,bf16f(uint16_t(pair>>16)),y1);
        }
        __syncthreads();
    }
    float *ov=out+size_t(vec)*512;
    ov[tid*2]=y0/total; ov[tid*2+1]=y1/total;
    if(FIN){
        __syncthreads();
        finish_vec<false>(ov,512,fin,fin.rd>0?fin.pos+(vec/fin.vpp)*fin.pos_step:0,
                          fin.dst?fin.dst+(long long)vec*fin.dst_stride:nullptr,vec);
    }
}

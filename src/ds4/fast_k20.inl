// Opt-in fast path for an unbiased 129280-way draw without penalties. The order of a score and
// its token id is the exact order used by sampler_kernel, including zeros and NaNs.
namespace maya::ds4::fast_k20 {
using maya::kernels::SamplerParams;
using maya::kernels::SpecList;
// Philox 4x32-10, the counter-based generator the phase asks for.  Counter-based matters because it makes the
// stream a function of (seed, position) rather than of how many draws came before - so a batch can be sampled
// in any order and a run is reproducible.
__device__ __forceinline__ uint32_t philox4x32_round(uint32_t& c0, uint32_t& c1, uint32_t& c2, uint32_t& c3,
                                                     uint32_t k0, uint32_t k1) {
    const uint32_t hi0 = __umulhi(0x9E3779B9u, c0);
    const uint32_t hi1 = __umulhi(0xBB67AE85u, c2);
    const uint32_t lo0 = 0x9E3779B9u * c0;
    const uint32_t lo1 = 0xBB67AE85u * c2;
    const uint32_t n0 = hi1 ^ c1 ^ k0;
    const uint32_t n1 = lo1;
    const uint32_t n2 = hi0 ^ c3 ^ k1;
    const uint32_t n3 = lo0;
    c0 = n0; c1 = n1; c2 = n2; c3 = n3;
    return 0;
}

__device__ __forceinline__ float philox_uniform(uint64_t seed, uint64_t counter) {
    uint32_t c0 = (uint32_t) counter, c1 = (uint32_t) (counter >> 32);
    uint32_t c2 = (uint32_t) seed, c3 = (uint32_t) (seed >> 32);
    for (int i = 0; i < 10; ++i) {
        philox4x32_round(c0, c1, c2, c3, (uint32_t) i, 0u);
    }
    // 24 bits of mantissa, so the value is uniform in [0,1) with no rounding to 1.0
    return (float) (c0 >> 8) * (1.0f / 16777216.0f);
}

// `count_in_history` and the penalty application, transcribed from `llama_sampler_penalties_apply`.
constexpr uint64_t kSpecDraftKey = 0x5bd1e9955bd1e995ull, kSpecAcceptKey = 0x9e3779b97f4a7c15ull,
                   kSpecResidKey = 0xc2b2ae3d27d4eb4full;

constexpr int V=129280, K=20, B=127, LD=128;
struct alignas(8) Key { unsigned u; int id; };
__device__ __forceinline__ unsigned key(float x) {
    unsigned u=__float_as_uint(x);
    if((u&0x7fffffff)>0x7f800000)return 0;
    if(u==0x80000000u)u=0;
    return (u>>31)?~u:u|0x80000000u;
}
// A lower bound for the Kth score: the Kth best group winner. If tied, earlier
// groups win. Each group is a contiguous set of token IDs.
__device__ __forceinline__ void cutoff(unsigned *best,int count,int tid,unsigned &lim,int &last){
    if(tid<count){
        unsigned x=best[tid];
        int z=0;
        #pragma unroll 8
        for(int i=0;i<count;i++) z+=best[i]>x||(best[i]==x&&i<tid);
        if(z==K-1){lim=x;last=tid;}
    }
}
__device__ __forceinline__ int rank(const Key *v,int n,Key x) {
    int z=0;
    #pragma unroll 8
    for(int i=0;i<n;i++)z+=v[i].u>x.u||(v[i].u==x.u&&v[i].id<x.id);
    return z;
}
__global__ void __launch_bounds__(256) local20(const float* __restrict__ logits,Key* __restrict__ tmp){
    const int tid=threadIdx.x,b=blockIdx.x,t=blockIdx.y;
    int off=b*1024+tid*4;
    constexpr int group=8;
    const int ng=b==B-1?32:128;
    __shared__ unsigned best[128],lim;
    __shared__ int last,num;
    __shared__ Key v[K*group];
    float4 r=off<V?*(const float4*)(logits+t*V+off):make_float4(0,0,0,0);
    unsigned u[4]={key(r.x),key(r.y),key(r.z),key(r.w)};
    unsigned a=max(max(u[0],u[1]),max(u[2],u[3]));
    a=max(a,__shfl_xor_sync(0xffffffffu,a,1));
    if(!(tid&1))best[tid/2]=a;
    if(!tid)num=0;
    __syncthreads();
    cutoff(best,ng,tid,lim,last);
    __syncthreads();
    if(off<V && (a>lim||(a==lim&&tid/2<=last))){
        #pragma unroll
        for(int i=0;i<4;i++) if(u[i]>lim||(u[i]==lim&&tid/2<=last)){
            int at=atomicAdd(&num,1);
            v[at]={u[i],off+i};
        }
    }
    __syncthreads();
    if(tid<num){
        Key x=v[tid];
        int z=rank(v,num,x);
        if(z<K)tmp[(t*K+z)*LD+b]=x;
    }
}
// Keep only groups that can still win. At most K groups of K entries each,
// even on an all-tie row. No approximate pruning.
template<int MODE>
__global__ void __launch_bounds__(512) merge20(const float* __restrict__ logits,const Key* __restrict__ tmp,
             SamplerParams p,int* __restrict__ out,SpecList* __restrict__ ql,const int* __restrict__ draft) {
    const int tid=threadIdx.x,t=blockIdx.x;
    __shared__ unsigned best[128],lim;
    __shared__ int last,num;
    __shared__ Key v[K*K];
    __shared__ int sel_ids[K];
    __shared__ float sel_logit[K];
    if(tid<B)best[tid]=tmp[t*K*LD+tid].u;
    if(!tid)num=0;
    __syncthreads();
    cutoff(best,B,tid,lim,last);
    __syncthreads();
    const int b=tid%LD;
    if(b<B && (best[b]>lim||(best[b]==lim&&b<=last))){
        #pragma unroll
        for(int r=tid/LD;r<K;r+=4){
            Key x=tmp[(t*K+r)*LD+b];
            if(x.u>lim||(x.u==lim&&b<=last)){
                int at=atomicAdd(&num,1);
                v[at]=x;
            }
        }
    }
    __syncthreads();
    if(tid<num){
        Key x=v[tid];
        int z=rank(v,num,x);
        if(z<K){sel_ids[z]=x.id;sel_logit[z]=logits[t*V+x.id];}
    }
    __syncthreads();

    const float inv_t=1.0f/p.temperature;
    // One warp evaluates exp and division in parallel. All sums follow the
    // reference in increasing index order, with identical precision and RNG keys.
    if(tid>=32)return;
    const unsigned all=0xffffffffu;
    const int ix=tid<K?tid:0;
    float lg=sel_logit[ix];int id=sel_ids[ix];
    float mx=sel_logit[0];
    #pragma unroll
    for(int i=1;i<K;i++)mx=fmaxf(mx,sel_logit[i]);
    int n_keep=K;
    if(p.top_p<1.0f){
        double a=exp(double(lg)-double(mx)),sum=0.;
        #pragma unroll
        for(int i=0;i<K;i++)sum+=__shfl_sync(all,a,i);
        double prob=a/sum,c=0.;
        #pragma unroll
        for(int i=0;i<K;i++){
            c+=__shfl_sync(all,prob,i);
            if(c>=double(p.top_p)){n_keep=i+1;break;}
        }
        n_keep=min(K,max(n_keep,p.min_keep));
    }
    if(p.min_p>0.f){
        const float th=sel_logit[0]+logf(p.min_p);
        unsigned ex=__ballot_sync(all,tid<n_keep&&lg<th);
        if(ex)n_keep=__ffs(ex)-1;
    }
    float smx=sel_logit[0]*inv_t;
    #pragma unroll
    for(int i=1;i<K;i++)if(i<n_keep)smx=fmaxf(smx,sel_logit[i]*inv_t);
    double et=exp(double(lg*inv_t)-double(smx)),s=0.;
    #pragma unroll
    for(int i=0;i<K;i++){
        double a=__shfl_sync(all,et,i);
        if(i<n_keep)s+=a;
    }
    const double w=et/s;
    const uint64_t count=p.counter+(uint64_t)t;
    if constexpr(MODE==1){
        if(!tid)ql[t].n=n_keep;
        if(tid<n_keep){ql[t].ids[tid]=id;ql[t].p[tid]=w;}
    }
    double prob=w;
    bool residual=false,resid_rng=false;
    if constexpr(MODE==2 || MODE==3) if(MODE==2 || t+1<int(gridDim.x)){
        const SpecList *q=ql+t;
        const int d=draft[t];
        const int target=tid==K?d:id;
        double qt=0.;
        for(int j=0;j<q->n&&j<64;j++){
            if(q->ids[j]==target){qt=q->p[j];break;}
        }
        double qd=__shfl_sync(all,qt,K);
        unsigned m=__ballot_sync(all,tid<n_keep&&id==d);
        double pd=__shfl_sync(all,w,m?__ffs(m)-1:0);
        if(!m)pd=0.;
        if(!(qd<=0.)){
            if(double(philox_uniform(p.seed^kSpecAcceptKey,count))*qd<pd){
                if(!tid)out[t]=d;
                return;
            }
            resid_rng=true;
            double r=(w-qt)>0.?w-qt:0.,sum=0.;
            #pragma unroll
            for(int i=0;i<K;i++){
                double a=__shfl_sync(all,r,i);
                if(i<n_keep)sum+=a;
            }
            if(sum>0.){residual=true;prob=r/sum;}
        }
    }
    const float u=philox_uniform(p.seed^(MODE==1?kSpecDraftKey:resid_rng?kSpecResidKey:0ull),count);
    double c=0.;
    int pick=sel_ids[n_keep-1];
    #pragma unroll
    for(int i=0;i<K;i++){
        double a=__shfl_sync(all,prob,i);
        if(i<n_keep && (!residual||a>0.)){
            if(residual)pick=sel_ids[i];
            c+=a;
            if(double(u)<c){pick=sel_ids[i];break;}
        }
    }
    if(!tid)out[t]=pick;
}
template<int MODE>
inline void launch(const float *x,int T,const SamplerParams &p,int *out,SpecList *q,const int *draft,Key *scratch,cudaStream_t s) {
    local20<<<dim3(B,T),256,0,s>>>(x,scratch);
    merge20<MODE><<<T,512,0,s>>>(x,scratch,p,out,q,draft);
}
}

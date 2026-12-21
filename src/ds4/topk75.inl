// Scoped SM75 indexer implementation. The general path remains available below.
namespace tk75 {
__device__ __forceinline__ uint32_t ord_key(float f) {
    const uint32_t b = __float_as_uint(f);
    return (b & 0x80000000u) ? ~b : (b | 0x80000000u);
}

// a block's selection over a sequence of n keys (key(i)): the k-th largest by four 8-bit radix passes, then everything
// above it and the first of its ties - placed by a block-wide scan in sequence order (not by atomics: the same rows, in
// the same order, run after run - the sparse attention sums them in that order).  emit(slot, i) takes pick i to its
// slot: LAYOUT 0 (the indexer's) the ones above the k-th in order, then its ties in order; LAYOUT 1 the picks as one run
// in sequence order (a row segment's candidates for topk_merge).  k < n; returns the k-th key
template <int LAYOUT, class Key, class Emit>
__device__ __forceinline__ uint32_t topk_block(int n, int k, Key key, Emit emit) {
    __shared__ unsigned hist[256];
    __shared__ uint32_t prefix_s, mask_s;
    __shared__ int remaining_s;
    __shared__ int warp_gt[32], warp_eq[32], warp_sel[32];
    __shared__ int base_gt, base_eq, base_sel;
    if (threadIdx.x == 0) {
        prefix_s = 0u;
        mask_s = 0u;
        remaining_s = k;
        base_gt = 0;
        base_eq = 0;
        base_sel = 0;
    }
    __syncthreads();
    for (int shift = 24; shift >= 0; shift -= 8) {
        for (int i = threadIdx.x; i < 256; i += blockDim.x) hist[i] = 0u;
        __syncthreads();
        const uint32_t prefix = prefix_s, mask = mask_s;
        for (int i = threadIdx.x; i < n; i += blockDim.x) {
            const uint32_t u = key(i);
            if ((u & mask) == prefix) atomicAdd(&hist[(u >> shift) & 0xffu], 1u);
        }
        __syncthreads();
        if (threadIdx.x<32){
            const int ln=threadIdx.x, high=255-ln*8;
            const int rem=remaining_s;
            int count[8],w=0;
            #pragma unroll
            for(int j=0;j<8;j++){count[j]=hist[high-j];w+=count[j];}
            int incl=w;
            #pragma unroll
            for(int o=1;o<32;o*=2){
                int t=__shfl_up_sync(0xffffffffu,incl,o);
                if(ln>=o)incl+=t;
            }
            int before=incl-w;
            if(before<rem && incl>=rem){
                #pragma unroll
                for(int j=0;j<8;j++){
                    if(before+count[j]>=rem){
                        prefix_s=prefix | ((uint32_t)(high-j)<<shift);
                        mask_s=mask | (0xffu<<shift);
                        remaining_s=rem-before;
                        break;
                    }
                    before+=count[j];
                }
            }
        }
        __syncthreads();
    }
    const uint32_t thr = prefix_s;
    const int remaining = remaining_s;
    const int n_gt = k - remaining;
    const int lane = threadIdx.x & 31, wp = threadIdx.x >> 5, nw = (int) blockDim.x >> 5;
    for (int i0 = 0; i0 < n; i0 += blockDim.x) {
        const int i = i0 + threadIdx.x;
        const uint32_t u = i < n ? key(i) : 0u;
        const bool gt = i < n && u > thr, eq = i < n && u == thr;
        const unsigned mg = __ballot_sync(0xffffffffu, gt), me = __ballot_sync(0xffffffffu, eq);
        if (lane == 0) {
            warp_gt[wp] = __popc(mg);
            warp_eq[wp] = __popc(me);
        }
        __syncthreads();
        int gt_w=warp_gt[lane], eq_w=warp_eq[lane];
        int both=gt_w + (eq_w<<16);
        #pragma unroll
        for(int o=1;o<32;o*=2){
            int v=__shfl_up_sync(0xffffffffu,both,o);
            if(lane>=o)both+=v;
        }
        int start=__shfl_sync(0xffffffffu,both-gt_w-(eq_w<<16),wp);
        int total=__shfl_sync(0xffffffffu,both,31);
        int tg=total&65535,te=total>>16;
        int bg=base_gt+(start&65535),be=base_eq+(start>>16);
        const unsigned below = (1u << lane) - 1u;
        const int e = be + __popc(me & below);   // (this one's place among the ties)
        if constexpr (LAYOUT == 0) {
            int slot = -1;
            if (gt) slot = bg + __popc(mg & below);
            else if (eq && e < remaining) slot = n_gt + e;
            if (slot >= 0) emit(slot, i);
            __syncthreads();
        } else {
            const bool sel = gt || (eq && e < remaining);
            const unsigned ms = __ballot_sync(0xffffffffu, sel);
            if (lane == 0) warp_sel[wp] = __popc(ms);
            __syncthreads();
            int ws=warp_sel[lane],sum=ws;
            #pragma unroll
            for(int o=1;o<32;o*=2) {
                int t=__shfl_up_sync(0xffffffffu,sum,o);
                if(lane>=o)sum+=t;
            }
            int bs=base_sel+__shfl_sync(0xffffffffu,sum-ws,wp);
            int ts=__shfl_sync(0xffffffffu,sum,31);
            if (sel) emit(bs + __popc(ms & below), i);
            __syncthreads();
            if (threadIdx.x == 0) base_sel += ts;
        }
        if (threadIdx.x == 0) {
            base_gt += tg;
            base_eq += te;
        }
        __syncthreads();
    }
    return thr;
}

// One 1024-thread CTA owns up to B*1024 input positions. All counts are
// pairs of 16-bit values (strictly greater count, tie count), no overflow
// at <=32768 entries. Output order is exactly the upstream selection order.
template<int B, bool SEG>
__device__ __forceinline__ uint32_t select_tiles(const float* vals,int n,int k,int *out,
                                                       float* sv,int *si,int lo,const int *cd,int blk) {
    const int tid=threadIdx.x,lane=tid&31,warp=tid/32;
    __shared__ unsigned hist[1][256],prefix,mask,left;
    __shared__ unsigned warp_base[B][32],tile_base[B];
    unsigned a[B];
    #pragma unroll
    for(int i=0;i<B;i++){
        const int at=i*1024+tid;
        a[i]=at<n?ord_key(vals[at]):0;
    }
    if(!tid){prefix=mask=0;left=unsigned(k);}
    __syncthreads();
    #pragma unroll 1
    for(int shift=24;shift>=0;shift-=8){
        for(int i=tid;i<1*256;i+=1024)hist[i/256][i%256]=0;
        __syncthreads();
        const unsigned p=prefix,m=mask,rem=left;
        #pragma unroll
        for(int i=0;i<B;i++){
            const unsigned u=a[i];
            if(i*1024+tid<n&&(u&m)==p)atomicAdd(&hist[warp%1][(u>>shift)&255],1u);
        }
        __syncthreads();
        if(tid<256){
            unsigned sum=hist[0][tid];
            #pragma unroll
            for(int g=1;g<1;g++)sum+=hist[g][tid];
            hist[0][tid]=sum;
        }
        __syncthreads();
        if(warp==0){
            unsigned v[8],total=0;
            #pragma unroll
            for(int j=0;j<8;j++){v[j]=hist[0][255-8*lane-j];total+=v[j];}
            unsigned cum=total;
            #pragma unroll
            for(int j=1;j<32;j*=2){
                unsigned x=__shfl_up_sync(0xffffffffu,cum,j);
                if(lane>=j)cum+=x;
            }
            unsigned b=cum-total;
            if(b<rem&&cum>=rem){
                #pragma unroll
                for(int j=0;j<8;j++){
                    if(b+v[j]>=rem){
                        prefix=p|(unsigned(255-8*lane-j)<<shift);
                        mask=m|(255u<<shift);
                        left=rem-b;
                        break;
                    }
                    b+=v[j];
                }
            }
        }
        __syncthreads();
    }
    const unsigned lim=prefix;
    #pragma unroll
    for(int i=0;i<B;i++){
        bool valid=i*1024+tid<n;
        unsigned g=__ballot_sync(0xffffffffu,valid&&a[i]>lim);
        unsigned e=__ballot_sync(0xffffffffu,valid&&a[i]==lim);
        if(!lane)warp_base[i][warp]=unsigned(__popc(g))+(unsigned(__popc(e))<<16);
    }
    __syncthreads();
    if(warp<B){
        unsigned v=warp_base[warp][lane],g=v;
        #pragma unroll
        for(int j=1;j<32;j*=2){
            unsigned x=__shfl_up_sync(0xffffffffu,g,j);
            if(lane>=j)g+=x;
        }
        warp_base[warp][lane]=g-v;
        if(lane==31)tile_base[warp]=g;
    }
    __syncthreads();
    unsigned inclusive=0;
    const unsigned below=(1u<<lane)-1u,rem=left;
    #pragma unroll
    for(int i=0;i<B;i++){
        const int at=i*1024+tid;
        const bool gt=at<n&&a[i]>lim,eq=at<n&&a[i]==lim;
        unsigned w=inclusive+warp_base[i][warp];
        unsigned g=(w&65535)+__popc(__ballot_sync(0xffffffffu,gt)&below);
        unsigned e=(w>>16)+__popc(__ballot_sync(0xffffffffu,eq)&below);
        if(gt||(eq&&e<rem)){
            if constexpr(SEG){
                unsigned slot=g+min(e,rem);
                sv[slot]=vals[at];si[slot]=lo+at;
            }else{
                unsigned slot=gt?g:unsigned(k)-rem+e;
                out[slot]=cd?cd[at/blk]*blk+at%blk:at;
            }
        }
        inclusive+=tile_base[i];
    }
    return lim;
}
// a block a row: the k-th largest key by four 8-bit radix passes, then everything above it and enough of its ties
__global__ void __launch_bounds__(1024) topk_kernel(const float* __restrict__ vals, long long stride, Rows r,
                                                    const int* __restrict__ cand, int cand_stride, int blk,
                                                    int* __restrict__ out, int out_stride) {
    pdl_wait();
    pdl_trigger();
    __shared__ unsigned hist[256];
    __shared__ uint32_t prefix_s, mask_s;
    __shared__ int remaining_s;
    __shared__ int cnt_gt, cnt_eq;
    const int t = blockIdx.x;
    int n, k;
    rows_at(r, t, n, k);
    vals += (long long) t * stride;
    out += (size_t) t * out_stride;
    const int* cd = cand != nullptr ? cand + (size_t) t * cand_stride : nullptr;
    if (n <= 0) return;
    if (k >= n) {
        for (int i = threadIdx.x; i < n; i += blockDim.x) out[i] = cd != nullptr ? cd[i / blk] * blk + i % blk : i;
        return;
    }
    if(n<=4096)select_tiles<4,false>(vals,n,k,out,nullptr,nullptr,0,cd,blk);
    else if(n<=16384)select_tiles<16,false>(vals,n,k,out,nullptr,nullptr,0,cd,blk);
    else if(n<=32768)select_tiles<32,false>(vals,n,k,out,nullptr,nullptr,0,cd,blk);
    else topk_block<0>(n,k,[&](int i){return ord_key(vals[i]);},
                           [&](int slot,int i){out[slot]=cd?cd[i/blk]*blk+i%blk:i;});
}

// a few rows of many positions (a decode window's): each row in P segments, a block each - its own top k, in position
// order (every one of the row's picks in it is among them: fewer than k of the row's lie above the row's k-th value,
// and its ties there are the segment's first) - then a block a row over the segments' runs, in position order too: the
// picks and the order topk_kernel gives, a row's passes spread over P blocks instead of one
__global__ void __launch_bounds__(1024) topk_seg_kernel(const float* __restrict__ vals, long long stride, Rows r, int P,
                                                        int K, float* __restrict__ sv, int* __restrict__ si,
                                                        int* __restrict__ sn, uint32_t* __restrict__ sk) {
    pdl_wait();
    pdl_trigger();
    const int p = blockIdx.x, t = blockIdx.y;
    int n, k;
    rows_at(r, t, n, k);
    if (n <= 0 || k >= n) return;   // (the merge takes the whole row)
    vals += (long long) t * stride;
    const int S = (n + P - 1) / P, lo = p * S, ns = max(0, min(n, lo + S) - lo);
    float* cv = sv + ((size_t) t * P + p) * K;
    int* ci = si + ((size_t) t * P + p) * K;
    if (ns <= k) {   // (all of it: no floor)
        for (int i = threadIdx.x; i < ns; i += blockDim.x) cv[i] = vals[lo + i], ci[i] = lo + i;
        if (threadIdx.x == 0) sn[t * P + p] = ns, sk[t * P + p] = 0u;
        return;
    }
    const uint32_t kth = ns<=16384 ? select_tiles<16,true>(vals+lo,ns,k,nullptr,cv,ci,lo,nullptr,1) : topk_block<1>(ns, k, [&](int i) { return ord_key(vals[lo + i]); },
                                       [&](int slot, int i) { cv[slot] = vals[lo + i], ci[slot] = lo + i; });
    if (threadIdx.x == 0) sn[t * P + p] = k, sk[t * P + p] = kth;   // (the row's k-th is at least the segment's)
}
// the merge: only the segments' picks at or above the largest segment's k-th (the row's k-th is at least that) - into
// shared memory in position order, then topk_block over them (all of the candidates when more than kMergeCap pass: with
// 16K-position segments ~3% of a row pass, 8192 of them past 256K positions).  The cap a device takes leaves 4 KB of
// its shared memory a block for the kernel's own (~2 KB: its offsets, topk_block's histogram): 64 KB a block (AMD,
// Turing) gives 7680, 96 KB+ the full 8192 - 8192 x 8 bytes on a 64 KB device failed the launch ("invalid argument"
// from 32,768 positions on, the first rows long enough for the segments).  A smaller cap only sends rows with more
// candidates to the all-candidates way: the same picks.
constexpr int kMergeCap = 8192;
__global__ void __launch_bounds__(1024) topk_merge_kernel(Rows r, int P, int K, const float* __restrict__ sv,
                                                          const int* __restrict__ si, const int* __restrict__ sn,
                                                          const uint32_t* __restrict__ sk, const int* __restrict__ cand,
                                                          int cand_stride, int blk, int* __restrict__ out,
                                                          int out_stride, int cap) {
    pdl_wait();
    pdl_trigger();
    __shared__ int off[kTopkSegMax + 1];
    __shared__ uint32_t floor_s;
    extern __shared__ __align__(16) uint8_t merge_smem[];   // [cap] values, then [cap] positions
    float* mv = (float*) merge_smem;
    int* mi = (int*) (merge_smem + (size_t) cap * 4);
    __shared__ int warp_n[32], base_n;
    const int t = blockIdx.x;
    int n, k;
    rows_at(r, t, n, k);
    out += (size_t) t * out_stride;
    const int* cd = cand != nullptr ? cand + (size_t) t * cand_stride : nullptr;
    if (n <= 0) return;
    if (k >= n) {
        for (int i = threadIdx.x; i < n; i += blockDim.x) out[i] = cd != nullptr ? cd[i / blk] * blk + i % blk : i;
        return;
    }
    if (threadIdx.x == 0) {
        off[0] = 0;
        uint32_t f = 0u;
        for (int p = 0; p < P; ++p) {
            off[p + 1] = off[p] + sn[t * P + p];
            f = max(f, sk[t * P + p]);
        }
        floor_s = f;
        base_n = 0;
    }
    __syncthreads();
    const float* cv = sv + (size_t) t * P * K;
    const int* ci = si + (size_t) t * P * K;
    const uint32_t fl = floor_s;
    const int lane = threadIdx.x & 31, wp = threadIdx.x >> 5, nw = (int) blockDim.x >> 5;
    bool fits = true;
    for (int p = 0; p < P && fits; ++p) {   // (each segment's run in order, the passing ones packed in order)
        const int c = off[p + 1] - off[p];
        for (int j0 = 0; j0 < c; j0 += blockDim.x) {
            const int j = j0 + threadIdx.x;
            const float x = j < c ? cv[(size_t) p * K + j] : 0.0f;
            const bool keep = j < c && ord_key(x) >= fl;
            const unsigned m = __ballot_sync(0xffffffffu, keep);
            if (lane == 0) warp_n[wp] = __popc(m);
            __syncthreads();
            int local_n=warp_n[lane],sum=local_n;
            #pragma unroll
            for(int o=1;o<32;o*=2){
                int t=__shfl_up_sync(0xffffffffu,sum,o);
                if(lane>=o)sum+=t;
            }
            int b=base_n+__shfl_sync(0xffffffffu,sum-local_n,wp),tot=__shfl_sync(0xffffffffu,sum,31);
            const int at = b + __popc(m & ((1u << lane) - 1u));
            if (keep && at < cap) mv[at] = x, mi[at] = ci[(size_t) p * K + j];
            __syncthreads();
            if (threadIdx.x == 0) base_n += tot;
            __syncthreads();
            if (base_n > cap) {
                fits = false;
                break;
            }
        }
    }
    if (fits) {
        topk_block<0>(base_n, k, [&](int i) { return ord_key(mv[i]); }, [&](int slot, int i) {
            const int x = mi[i];
            out[slot] = cd != nullptr ? cd[x / blk] * blk + x % blk : x;
        });
        return;
    }
    auto at = [&](int i) {   // (all of them: candidate i in segment p's run, from off[p])
        int lo = 0, hi = P;
        while (hi - lo > 1) {
            const int mid = (lo + hi) >> 1;
            if (off[mid] <= i) lo = mid;
            else hi = mid;
        }
        return (size_t) lo * K + (i - off[lo]);
    };
    topk_block<0>(off[P], k, [&](int i) { return ord_key(cv[at(i)]); }, [&](int slot, int i) {
        const int x = ci[at(i)];
        out[slot] = cd != nullptr ? cd[x / blk] * blk + x % blk : x;
    });
}


inline void pick(const float* vals, long long stride, int T, const Rows& r, const int* cand, int cand_stride, int blk,
          int* out, int out_stride, cudaStream_t s, const TopkScratch* sc) {

    if (sc != nullptr && T <= sc->T) {   // (a few long rows: spread over segments)
        int nmax = 0, kmax = 0;
        for (int t = 0; t < T; ++t) {
            int n = 0, k = 0;
            if (r.gen == 0) n = r.n[t], k = r.k[t];
            else {
                const int nn = (int) ((r.p0 + t + 1) / r.R), cb = std::min(r.ccap, (nn + r.blk - 1) / r.blk);
                switch (r.gen) {
                case 1: n = nn, k = std::min(r.kcap, nn); break;
                case 2: n = nn, k = cb; break;
                case 3: n = cb * r.blk, k = std::min(r.kcap, nn); break;
                default: n = (nn + r.blk - 1) / r.blk, k = r.kcap; break;
                }
            }
            nmax = std::max(nmax, n), kmax = std::max(kmax, k);
        }
        if (nmax >= kTopkSegMin && kmax <= sc->K) {
            const int P = std::min(sc->P, std::max(2, (nmax + kTopkSeg - 1) / kTopkSeg));
            pdl_launch(topk_seg_kernel, dim3(P, T), 1024, 0, s, vals, stride, r, P, sc->K, sc->val, sc->idx, sc->cnt, sc->kth);
            static std::atomic<int> merge_cap[64];   // (each device's cap, its shared memory opted in; 0: not yet)
            int dev = 0;
            cudaGetDevice(&dev);
            int cap = merge_cap[dev & 63].load(std::memory_order_relaxed);
            if (cap == 0) {
                int optin = 0;
                cudaDeviceGetAttribute(&optin, cudaDevAttrMaxSharedMemoryPerBlockOptin, dev);
                cap = std::max(1024, std::min(kMergeCap, (optin - 4096) / 8)) & ~31;
                cudaFuncSetAttribute(topk_merge_kernel, cudaFuncAttributeMaxDynamicSharedMemorySize, cap * 8);
                merge_cap[dev & 63].store(cap, std::memory_order_relaxed);
            }
            pdl_launch(topk_merge_kernel, T, 1024, (size_t) cap * 8, s, r, P, sc->K, sc->val, sc->idx, sc->cnt, sc->kth, cand,
                       cand_stride, blk, out, out_stride, cap);
            return;
        }
    }
    pdl_launch(topk_kernel, T, 1024, 0, s, vals, stride, r, cand, cand_stride, blk, out, out_stride);
}

} // namespace tk75

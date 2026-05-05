/*
 * hexxagon_engine.c — Native C AI for Hexxagon (compiles to WASM via Emscripten)
 *
 * Build:
 *   emcc hexxagon_engine.c -O3 -o hexxagon_engine.js \
 *     -s WASM=1 -s MODULARIZE=1 -s EXPORT_NAME='HexxagonEngine' \
 *     -s EXPORTED_FUNCTIONS='["_wasm_init","_wasm_get_move","_wasm_get_score","_wasm_get_nodes","_wasm_get_depth","_wasm_get_elapsed","_malloc","_free"]' \
 *     -s EXPORTED_RUNTIME_METHODS='["HEAP8"]' \
 *     -s ALLOW_MEMORY_GROWTH=1
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#define EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define EXPORT
#endif

/* ── Constants ─────────────────────────────────────────────────────── */
#define NC       61
#define RAD       4
#define MAXPLY   64
#define WIN_ELIM 100000
#define WIN_BOARD 500000
#define INF      9999999

/* TT: 256K entries × ~16 bytes = 4 MB — fits in L3 cache */
#define TT_BITS  18
#define TT_SIZE  (1 << TT_BITS)
#define TT_MASK  (TT_SIZE - 1)

#define EXACT 0
#define LOWER 1
#define UPPER 2

/* ── Grid ──────────────────────────────────────────────────────────── */
static int8_t  QC[NC], RC[NC];
static int8_t  IDX_MAP[9][9];          /* [q+4][r+4] */
static uint8_t ADJ6[NC][6],  ADJ6N[NC];
static uint8_t ADJ12[NC][12], ADJ12N[NC];
static uint64_t ADJ6_BB[NC], ADJ12_BB[NC]; /* bitboard masks */
static int8_t  CENTER_W[NC];           /* 4=center, 0=edge */

/* ── Zobrist ───────────────────────────────────────────────────────── */
static uint64_t ZOB[NC][4]; /* ZOB[cell][val+1], val ∈ {-1,0,1,2} */
static uint64_t ZSIDE;

/* ── TT ────────────────────────────────────────────────────────────── */
typedef struct {
    uint64_t key;
    int32_t  score;
    int8_t   depth;
    uint8_t  flag;
    uint8_t  from, to, is_clone;
    uint8_t  _pad;
} TTEntry;
static TTEntry TT[TT_SIZE];

/* ── Search state (lives across recursive calls) ───────────────────── */
static uint64_t _nodes;
static int      _timed_out;
static clock_t  _search_start;
static int      _time_limit_clocks;

/* ── Board ─────────────────────────────────────────────────────────── */
static int8_t   _bd[NC];
static uint64_t _p1bb, _p2bb, _embb;
static uint64_t _pos_hash; /* incremental Zobrist (no side) */

/* ── Piece lists with O(1) add/remove ─────────────────────────────── */
static uint8_t _pl[3][NC];
static uint8_t _pln[3];
static int8_t  _plp[3][NC];

static inline void add_pc(int pl, int c) {
    int p = _pln[pl]++;
    _pl[pl][p] = c; _plp[pl][c] = p;
}
static inline void rm_pc(int pl, int c) {
    int p = _plp[pl][c], last = _pl[pl][--_pln[pl]];
    _pl[pl][p] = last; _plp[pl][last] = p; _plp[pl][c] = -1;
}

/* ── Undo stack ────────────────────────────────────────────────────── */
static uint8_t _ud_n[MAXPLY];
static uint8_t _ud_caps[MAXPLY][6];

/* ── Move buffers per ply ─────────────────────────────────────────── */
static uint32_t _mv_buf[MAXPLY][200];
static int32_t  _mv_scr[MAXPLY][200];
static uint8_t  _cd_buf[MAXPLY][NC];

/* ── Killers + history ─────────────────────────────────────────────── */
static uint32_t _kill[MAXPLY][2];
static int32_t  _hist[NC * NC];

/* ── Result ───────────────────────────────────────────────────────── */
static int32_t _res_score, _res_nodes, _res_depth, _res_elapsed;

/* ══════════════════════════════════════════════════════════════════════
   BITBOARD UTILS
   ══════════════════════════════════════════════════════════════════════ */
static inline int popcount64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_popcountll(x);
#else
    x -= (x >> 1) & 0x5555555555555555ULL;
    x  = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x  = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (int)((x * 0x0101010101010101ULL) >> 56);
#endif
}
static inline int ctz64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(x);
#else
    int n = 0;
    if (!(x & 0xFFFFFFFFULL)) { n += 32; x >>= 32; }
    if (!(x & 0x0000FFFFULL)) { n += 16; x >>= 16; }
    if (!(x & 0x000000FFULL)) { n +=  8; x >>=  8; }
    if (!(x & 0x0000000FULL)) { n +=  4; x >>=  4; }
    if (!(x & 0x00000003ULL)) { n +=  2; x >>=  2; }
    if (!(x & 0x00000001ULL))   n++;
    return n;
#endif
}
static inline int cent_sum(uint64_t bb) {
    int s = 0;
    while (bb) { int i = ctz64(bb); bb &= bb-1; s += CENTER_W[i]; }
    return s;
}

/* ══════════════════════════════════════════════════════════════════════
   GRID INIT
   ══════════════════════════════════════════════════════════════════════ */
static void init_grid(void) {
    static const int DIR6[6][2]  = {{1,0},{1,-1},{0,-1},{-1,0},{-1,1},{0,1}};
    static const int DIR12[12][2]= {{2,0},{2,-1},{2,-2},{1,1},{1,-2},{0,2},
                                    {0,-2},{-1,2},{-1,-1},{-2,2},{-2,1},{-2,0}};
    int i = 0;
    memset(IDX_MAP, -1, sizeof(IDX_MAP));
    for (int q = -RAD; q <= RAD; q++) for (int r = -RAD; r <= RAD; r++) {
        int s = -q-r, aq=q<0?-q:q, ar=r<0?-r:r, as=s<0?-s:s;
        if (aq>RAD||ar>RAD||as>RAD) continue;
        QC[i]=q; RC[i]=r; IDX_MAP[q+RAD][r+RAD]=i;
        int d = aq > ar ? aq : ar; if (as > d) d = as;
        CENTER_W[i] = RAD - d;
        i++;
    }
    for (i = 0; i < NC; i++) {
        int q=QC[i], r=RC[i];
        ADJ6N[i]=0; ADJ12N[i]=0; ADJ6_BB[i]=0; ADJ12_BB[i]=0;
        for (int d=0;d<6;d++) {
            int nq=q+DIR6[d][0], nr=r+DIR6[d][1], ns=-nq-nr;
            int aq=nq<0?-nq:nq, ar=nr<0?-nr:nr, as=ns<0?-ns:ns;
            if (aq>RAD||ar>RAD||as>RAD) continue;
            int j=IDX_MAP[nq+RAD][nr+RAD];
            if (j>=0){ADJ6[i][ADJ6N[i]++]=j; ADJ6_BB[i]|=(1ULL<<j);}
        }
        for (int d=0;d<12;d++) {
            int nq=q+DIR12[d][0], nr=r+DIR12[d][1], ns=-nq-nr;
            int aq=nq<0?-nq:nq, ar=nr<0?-nr:nr, as=ns<0?-ns:ns;
            if (aq>RAD||ar>RAD||as>RAD) continue;
            int j=IDX_MAP[nq+RAD][nr+RAD];
            if (j>=0){ADJ12[i][ADJ12N[i]++]=j; ADJ12_BB[i]|=(1ULL<<j);}
        }
    }
}

/* ══════════════════════════════════════════════════════════════════════
   ZOBRIST INIT
   ══════════════════════════════════════════════════════════════════════ */
static uint64_t _rng = 0x123456789ABCDEF0ULL;
static uint64_t rng64(void) {
    _rng ^= _rng<<13; _rng ^= _rng>>7; _rng ^= _rng<<17; return _rng;
}
static void init_zobrist(void) {
    for (int i=0;i<NC;i++) for (int v=0;v<4;v++) ZOB[i][v]=rng64();
    ZSIDE=rng64();
}

/* ══════════════════════════════════════════════════════════════════════
   BOARD OPS
   ══════════════════════════════════════════════════════════════════════ */
static void init_board(const int8_t *arr) {
    memcpy(_bd, arr, NC);
    _pln[1]=0; _pln[2]=0;
    memset(_plp[1],-1,NC); memset(_plp[2],-1,NC);
    _p1bb=0; _p2bb=0; _embb=0; _pos_hash=0;
    for (int i=0;i<NC;i++) {
        int8_t v=arr[i];
        _pos_hash ^= ZOB[i][(v+1)&3];
        if      (v==1){add_pc(1,i);_p1bb|=(1ULL<<i);}
        else if (v==2){add_pc(2,i);_p2bb|=(1ULL<<i);}
        else if (v==0) _embb|=(1ULL<<i);
    }
}

static void make_move(uint32_t mv, int ply) {
    int from=mv&63, to=(mv>>6)&63, is_clone=(mv>>12)&1;
    int pl=_bd[from], op=3-pl;
    uint64_t to_bit = 1ULL<<to;

    /* to: empty → pl */
    _pos_hash ^= ZOB[to][1] ^ ZOB[to][pl+1];
    _bd[to]=pl; _embb&=~to_bit;
    if(pl==1){_p1bb|=to_bit;}else{_p2bb|=to_bit;}

    if (is_clone) {
        add_pc(pl, to);
    } else {
        uint64_t fr_bit=1ULL<<from;
        _pos_hash ^= ZOB[from][pl+1] ^ ZOB[from][1];
        _bd[from]=0; _embb|=fr_bit;
        if(pl==1){_p1bb&=~fr_bit;}else{_p2bb&=~fr_bit;}
        rm_pc(pl,from); add_pc(pl,to);
    }

    /* Captures */
    uint64_t opp_bb = pl==1 ? _p2bb : _p1bb;
    uint64_t caps_bb = ADJ6_BB[to] & opp_bb;
    int nc=0;
    while (caps_bb) {
        int nb=ctz64(caps_bb); caps_bb&=caps_bb-1;
        uint64_t nb_bit=1ULL<<nb;
        _ud_caps[ply][nc++]=nb;
        _pos_hash ^= ZOB[nb][op+1] ^ ZOB[nb][pl+1];
        _bd[nb]=pl; rm_pc(op,nb); add_pc(pl,nb);
        if(pl==1){_p1bb|=nb_bit;_p2bb&=~nb_bit;}
        else{_p2bb|=nb_bit;_p1bb&=~nb_bit;}
    }
    _ud_n[ply]=nc;
}

static void unmake_move(uint32_t mv, int ply) {
    int from=mv&63, to=(mv>>6)&63, is_clone=(mv>>12)&1;
    int pl=_bd[to], op=3-pl;
    uint64_t to_bit=1ULL<<to;
    int nc=_ud_n[ply];

    for (int i=nc-1;i>=0;i--) {
        int nb=_ud_caps[ply][i]; uint64_t nb_bit=1ULL<<nb;
        _pos_hash ^= ZOB[nb][pl+1] ^ ZOB[nb][op+1];
        _bd[nb]=op; rm_pc(pl,nb); add_pc(op,nb);
        if(pl==1){_p1bb&=~nb_bit;_p2bb|=nb_bit;}
        else{_p2bb&=~nb_bit;_p1bb|=nb_bit;}
    }
    _pos_hash ^= ZOB[to][pl+1] ^ ZOB[to][1];
    _bd[to]=0; rm_pc(pl,to); _embb|=to_bit;
    if(pl==1){_p1bb&=~to_bit;}else{_p2bb&=~to_bit;}

    if (!is_clone) {
        uint64_t fr_bit=1ULL<<from;
        _pos_hash ^= ZOB[from][1] ^ ZOB[from][pl+1];
        _bd[from]=pl; add_pc(pl,from); _embb&=~fr_bit;
        if(pl==1){_p1bb|=fr_bit;}else{_p2bb|=fr_bit;}
    }
}

/* ══════════════════════════════════════════════════════════════════════
   MOVE GENERATION
   ══════════════════════════════════════════════════════════════════════ */
static int gen_moves(int pl, int ply) {
    uint64_t mybb = pl==1 ? _p1bb : _p2bb;
    uint64_t opbb = pl==1 ? _p2bb : _p1bb;
    uint32_t *buf = _mv_buf[ply];
    uint8_t  *cd  = _cd_buf[ply];
    memset(cd, 0, NC);
    int n = 0;

    /* Clone: iterate over empty cells */
    uint64_t em = _embb;
    while (em) {
        int to=ctz64(em); em&=em-1;
        uint64_t adj = ADJ6_BB[to] & mybb;
        if (!adj) continue;
        int from=ctz64(adj);
        int caps=popcount64(ADJ6_BB[to] & opbb);
        buf[n++] = (uint32_t)(from|(to<<6)|(1<<12)|(caps<<13));
        cd[to]=1;
    }

    /* Jump: from each own piece */
    for (int pi=0;pi<_pln[pl];pi++) {
        int from=_pl[pl][pi];
        uint64_t jumps=ADJ12_BB[from] & _embb;
        while (jumps) {
            int to=ctz64(jumps); jumps&=jumps-1;
            if (cd[to]) continue;
            int caps=popcount64(ADJ6_BB[to] & opbb);
            buf[n++] = (uint32_t)(from|(to<<6)|(caps<<13));
        }
    }
    return n;
}

static int has_moves(int pl) {
    uint64_t mybb = pl==1 ? _p1bb : _p2bb;
    uint64_t b=mybb;
    while (b) {
        int from=ctz64(b); b&=b-1;
        if ((ADJ6_BB[from]|ADJ12_BB[from]) & _embb) return 1;
    }
    return 0;
}

/* ══════════════════════════════════════════════════════════════════════
   EVALUATION
   ══════════════════════════════════════════════════════════════════════ */
static int evaluate(int for_pl) {
    uint64_t mybb = for_pl==1 ? _p1bb : _p2bb;
    uint64_t opbb = for_pl==1 ? _p2bb : _p1bb;
    int mc=popcount64(mybb), oc=popcount64(opbb), ec=popcount64(_embb);

    if (oc==0) return WIN_ELIM+mc;
    if (mc==0) return -(WIN_ELIM+oc);
    if (ec==0) { int d=mc-oc; return d>0?WIN_BOARD+d:d<0?-(WIN_BOARD-d):0; }

    /* Phase: 0=early/mid, 1=late endgame */
    int late = ec < 12;

    /* Center control */
    int cent = (cent_sum(mybb) - cent_sum(opbb)) * (late ? 3 : 6);

    /* Mobility: clone-reachable empty cells — KEY strategic resource */
    uint64_t my_mob=0, op_mob=0, b=mybb;
    while (b){int i=ctz64(b);b&=b-1;my_mob|=ADJ6_BB[i];}
    b=opbb; while (b){int i=ctz64(b);b&=b-1;op_mob|=ADJ6_BB[i];}
    int my_mob_cnt = popcount64(my_mob&_embb);
    int op_mob_cnt = popcount64(op_mob&_embb);
    int mob = (my_mob_cnt - op_mob_cnt) * (late ? 6 : 15);

    /* Cluster: adjacency between own pieces */
    int my_clust=0, op_clust=0;
    b=mybb; while(b){int i=ctz64(b);b&=b-1;my_clust+=popcount64(ADJ6_BB[i]&mybb);}
    b=opbb; while(b){int i=ctz64(b);b&=b-1;op_clust+=popcount64(ADJ6_BB[i]&opbb);}
    int cluster = (my_clust - op_clust) * 4;

    /* Frontier: penalty for own pieces adjacent to opponent (exposed) */
    int my_front=0, op_front=0;
    b=mybb; while(b){int i=ctz64(b);b&=b-1;if(ADJ6_BB[i]&opbb)my_front++;}
    b=opbb; while(b){int i=ctz64(b);b&=b-1;if(ADJ6_BB[i]&mybb)op_front++;}
    int frontier = (op_front - my_front) * 10;

    /* Capture potential: adjacent enemy pieces summed over all own pieces */
    int my_cap=0, op_cap=0;
    b=mybb; while(b){int i=ctz64(b);b&=b-1;my_cap+=popcount64(ADJ6_BB[i]&opbb);}
    b=opbb; while(b){int i=ctz64(b);b&=b-1;op_cap+=popcount64(ADJ6_BB[i]&mybb);}
    int cap_pot = (my_cap - op_cap) * 5;

    return (mc-oc)*100 + cent + mob + cluster + frontier + cap_pot;
}

/* ══════════════════════════════════════════════════════════════════════
   MOVE ORDERING
   ══════════════════════════════════════════════════════════════════════ */
static void sort_moves(int n, int ply, int hmf, int hmt) {
    uint32_t *buf=_mv_buf[ply]; int32_t *scr=_mv_scr[ply];
    uint32_t k0=_kill[ply][0], k1=_kill[ply][1];
    for (int i=0;i<n;i++) {
        uint32_t mv=buf[i];
        int from=mv&63, to=(mv>>6)&63, ic=(mv>>12)&1, caps=(mv>>13)&15;
        int32_t s;
        if (hmf>=0&&from==hmf&&to==hmt) s=1000000;
        else if (caps>0) s=500000+caps*50000;
        else if (k0&&from==(int)(k0&63)&&to==(int)((k0>>6)&63)) s=400000;
        else if (k1&&from==(int)(k1&63)&&to==(int)((k1>>6)&63)) s=390000;
        else { s=ic?10000:5000; s+=CENTER_W[to]*200; s+=_hist[from*NC+to]; }
        scr[i]=s;
    }
    for (int i=1;i<n;i++) {
        int32_t sv=scr[i]; uint32_t mv=buf[i]; int j=i-1;
        while (j>=0&&scr[j]<sv){scr[j+1]=scr[j];buf[j+1]=buf[j];j--;}
        scr[j+1]=sv; buf[j+1]=mv;
    }
}

/* ══════════════════════════════════════════════════════════════════════
   ALPHA-BETA
   ══════════════════════════════════════════════════════════════════════ */
static int ab(int depth, int alpha, int beta, int is_max, int for_pl, int ply, int null_ok) {
    _nodes++;
    if ((_nodes & 8191)==0) {
        if (clock()-_search_start >= _time_limit_clocks) _timed_out=1;
    }
    if (_timed_out) return 0;

    int cur=is_max?for_pl:3-for_pl, opp=3-cur;
    uint64_t hash = _pos_hash ^ (is_max ? ZSIDE : 0);
    TTEntry *te = &TT[hash & TT_MASK];
    int hmf=-1, hmt=-1;

    if (te->key==hash) {
        if (te->from!=255){hmf=te->from; hmt=te->to;}
        if (te->depth>=depth) {
            if (te->flag==EXACT) return te->score;
            if (te->flag==LOWER&&te->score>alpha) alpha=te->score;
            if (te->flag==UPPER&&te->score<beta)  beta=te->score;
            if (alpha>=beta) return te->score;
        }
    }
    if (depth<=0) return evaluate(for_pl);

    /* Null-move pruning */
    if (null_ok&&is_max&&depth>=3&&_pln[for_pl]>=3) {
        int ec=popcount64(_embb);
        if (ec>=16) {
            int R=ec>30?3:2;
            int nr=ab(depth-1-R,beta-1,beta,0,for_pl,ply+1,0);
            if (!_timed_out&&nr>=beta) return beta;
        }
    }

    int n=gen_moves(cur,ply);
    if (n==0) {
        if (has_moves(opp)) return ab(depth-1,alpha,beta,!is_max,for_pl,ply+1,0);
        int d=_pln[for_pl]-_pln[3-for_pl];
        return d>0?WIN_BOARD+d:d<0?-(WIN_BOARD-d):0;
    }
    sort_moves(n,ply,hmf,hmt);

    int best=is_max?-INF:INF, bf=-1, bt2=-1, bc=0, orig_a=alpha;
    int fe_valid=0; int32_t fe=0;

    for (int i=0;i<n;i++) {
        uint32_t mv=_mv_buf[ply][i];
        int from=mv&63, to=(mv>>6)&63, ic=(mv>>12)&1, caps=(mv>>13)&15;

        /* Futility pruning */
        if (depth<=2&&is_max&&i>=1&&caps==0) {
            int margin=depth==1?120:250;
            if (!fe_valid){fe=evaluate(for_pl);fe_valid=1;}
            if (fe+margin<=alpha) continue;
        }

        int is_tt=hmf>=0&&from==hmf&&to==hmt;
        int is_k=(_kill[ply][0]&&from==(int)(_kill[ply][0]&63)&&to==(int)((_kill[ply][0]>>6)&63))||
                 (_kill[ply][1]&&from==(int)(_kill[ply][1]&63)&&to==(int)((_kill[ply][1]>>6)&63));

        make_move(mv,ply);

        /* LMR */
        double lmr_raw = 0.4+log((double)depth+1)*log((double)(i+1)+1)*(ic?0.25:0.38);
        int lmr = (int)lmr_raw;
        int do_lmr = i>=6&&caps==0&&!is_tt&&!is_k&&depth>=3&&ply>=1&&lmr>0;
        int rd = do_lmr ? (depth-1-lmr>1?depth-1-lmr:1) : depth-1;

        int res;
        if (i==0) {
            res=ab(depth-1,alpha,beta,!is_max,for_pl,ply+1,1);
        } else if (is_max) {
            res=ab(rd,alpha,alpha+1,0,for_pl,ply+1,1);
            if (!_timed_out&&res>alpha&&(rd<depth-1||res<beta))
                res=ab(depth-1,alpha,beta,0,for_pl,ply+1,1);
        } else {
            res=ab(rd,beta-1,beta,1,for_pl,ply+1,1);
            if (!_timed_out&&res<beta&&(rd<depth-1||res>alpha))
                res=ab(depth-1,alpha,beta,1,for_pl,ply+1,1);
        }

        unmake_move(mv,ply);
        if (_timed_out) break;

        if (is_max?res>best:res<best){best=res;bf=from;bt2=to;bc=ic;}
        if (is_max){if(best>alpha)alpha=best;}else{if(best<beta)beta=best;}

        if (alpha>=beta) {
            if (caps==0&&bf>=0) {
                uint32_t ek=(uint32_t)(bf|(bt2<<6));
                uint32_t k0=_kill[ply][0];
                if (!k0||(k0&63)!=(uint32_t)bf||((k0>>6)&63)!=(uint32_t)bt2)
                    {_kill[ply][1]=_kill[ply][0];_kill[ply][0]=ek;}
                _hist[bf*NC+bt2]+=depth*depth;
            }
            break;
        }
    }

    if (!_timed_out&&bf>=0) {
        uint8_t fl = best<=orig_a?UPPER : best>=beta?LOWER : EXACT;
        te->key=hash; te->score=best; te->depth=(int8_t)depth;
        te->flag=fl; te->from=(uint8_t)bf; te->to=(uint8_t)bt2; te->is_clone=(uint8_t)bc;
    }
    return best;
}

/* ══════════════════════════════════════════════════════════════════════
   ITERATIVE DEEPENING
   ══════════════════════════════════════════════════════════════════════ */
static uint32_t id_search(const int8_t *board, int pl, int time_ms) {
    init_board(board);
    _nodes=0; _timed_out=0;
    _search_start=clock();
    _time_limit_clocks = (int)((double)time_ms * 0.92 * CLOCKS_PER_SEC / 1000.0);
    /* Keep TT between moves — old entries still useful as hash moves */
    memset(_hist,0,sizeof(_hist));
    for (int i=0;i<MAXPLY;i++){_kill[i][0]=0;_kill[i][1]=0;}

    int bf=-1,bt=-1,bc=0,bs=0,reached_d=0;
    clock_t t0=clock();

    for (int d=1;d<=40;d++) {
        _timed_out=0;
        int asp=250;
        int al = (d>=4&&reached_d>0) ? bs-asp : -INF;
        int be = (d>=4&&reached_d>0) ? bs+asp :  INF;

        int score=ab(d,al,be,1,pl,0,1);
        if (_timed_out) break;

        if (al>-INF&&(score<=al||score>=be)) {
            _timed_out=0;
            score=ab(d,-INF,INF,1,pl,0,1);
            if (_timed_out) break;
        }

        uint64_t root_hash=_pos_hash^ZSIDE;
        TTEntry *te=&TT[root_hash&TT_MASK];
        if (te->key==root_hash&&te->from!=255) {
            bf=te->from; bt=te->to; bc=te->is_clone;
            bs=score; reached_d=d;
        }
        if (bf>=0&&(bs>WIN_ELIM*9/10||bs<-WIN_ELIM*9/10)) break;
    }

    _res_score   = bs;
    _res_nodes   = (int32_t)(_nodes > 2000000000ULL ? 2000000000 : _nodes);
    _res_depth   = reached_d;
    _res_elapsed = (int32_t)((clock()-t0)*1000/CLOCKS_PER_SEC);

    if (bf<0) {
        /* Fallback */
        int n=gen_moves(pl,0);
        if (n>0) { uint32_t mv=_mv_buf[0][0]; return mv&0x1FFF; }
        return 0xFFFF;
    }
    return (uint32_t)(bf|(bt<<6)|(bc<<12));
}

/* ══════════════════════════════════════════════════════════════════════
   PUBLIC API
   ══════════════════════════════════════════════════════════════════════ */
static int _initialized=0;

EXPORT void wasm_init(void) {
    if (_initialized) return;
    init_grid();
    init_zobrist();
    _initialized=1;
}

/**
 * board: pointer to int8[61]  (-1=blocked, 0=empty, 1=p1, 2=p2)
 * player: 1 or 2
 * time_ms: thinking time in milliseconds
 * returns: encoded move (from | to<<6 | isClone<<12), or 0xFFFF if no move
 */
EXPORT int wasm_get_move(const int8_t *board, int player, int time_ms) {
    wasm_init();
    return (int)id_search(board, player, time_ms);
}

EXPORT int wasm_get_score(void)   { return _res_score;   }
EXPORT int wasm_get_nodes(void)   { return _res_nodes;   }
EXPORT int wasm_get_depth(void)   { return _res_depth;   }
EXPORT int wasm_get_elapsed(void) { return _res_elapsed; }

// Built in a separate translation unit from the callee, with no LTO.
// Unicorn executes these ordinary C call sites as an independent ABI reference.
typedef unsigned long long u64;
typedef unsigned __int128 u128;
typedef struct { u64 first, second; } Pair;

extern Pair split11(u64,u64,u64,u64,u64,u64,u64,u64,u64,u64,u64);
extern u64 mixed(signed char,unsigned char,short,unsigned short,int,unsigned int,
                 long long,u64,int,unsigned int);
extern Pair pair_boundary(u64,u64,u64,u64,u64,u64,u64,Pair,u64);
extern void write_last(u64,u64,u64,u64,u64,u64,u64,u64,void*);
extern unsigned *advance(unsigned*);
extern int difference(int,int);
extern u128 wide(u64,u128,u64);
extern Pair in_registers(u64,Pair,u64);
extern Pair wide_stack(u64,u64,u64,u64,u64,u64,u64,u64,u64,u128,u64);

#define FIRST7 v[0],v[1],v[2],v[3],v[4],v[5],v[6]
#define FIRST9 FIRST7,v[7],v[8]
static inline u128 join(const u64 *p) { return (u128)p[0] | ((u128)p[1] << 64); }

Pair call_split11(const u64 *v) { return split11(FIRST9,v[9],v[10]); }
u64 call_mixed(const u64 *v) { return mixed(FIRST9,v[9]); }
Pair call_pair_boundary(const u64 *v) {
    return pair_boundary(FIRST7,(Pair){v[7],v[8]},v[9]);
}
void call_write_last(const u64 *v) { write_last(FIRST7,v[7],(void*)v[8]); }
unsigned *call_advance(const u64 *v) { return advance((unsigned*)v[0]); }
int call_difference(const u64 *v) { return difference(v[0],v[1]); }
u128 call_wide(const u64 *v) { return wide(v[0],join(v+1),v[3]); }
Pair call_in_registers(const u64 *v) { return in_registers(v[0],(Pair){v[1],v[2]},v[3]); }
Pair call_wide_stack(const u64 *v) { return wide_stack(FIRST9,join(v+9),v[11]); }

extern float blend(float,float,float);
extern double ratio(double,double);
extern double weighted(int,float,double,int,float);
extern float narrow(double);
extern double sum10(double,double,double,double,double,double,double,double,double,double);
extern float update(float*,float,float);
extern double spill(float,int,float,int,float,int,float,int,float,int,float,int,float,int,float,int,float,int,double);

static float single(u64 raw) {
    float value;
    __builtin_memcpy(&value, &raw, sizeof(value));
    return value;
}
static double real64(u64 raw) {
    double value;
    __builtin_memcpy(&value, &raw, sizeof(value));
    return value;
}
#define S(i) single(v[i])
#define D(i) real64(v[i])
float call_blend(const u64 *v) { return blend(S(0),S(1),S(2)); }
double call_ratio(const u64 *v) { return ratio(D(0),D(1)); }
double call_weighted(const u64 *v) { return weighted(v[0],S(1),D(2),v[3],S(4)); }
float call_narrow(const u64 *v) { return narrow(D(0)); }
double call_sum10(const u64 *v) { return sum10(D(0),D(1),D(2),D(3),D(4),D(5),D(6),D(7),D(8),D(9)); }
float call_update(const u64 *v) { return update((float*)v[0],S(1),S(2)); }
double call_spill(const u64 *v) {
    return spill(S(0),v[1],S(2),v[3],S(4),v[5],S(6),v[7],S(8),v[9],S(10),v[11],
                 S(12),v[13],S(14),v[15],S(16),v[17],D(18));
}

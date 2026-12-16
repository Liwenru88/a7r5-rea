"""从冻结源逐项派生24槽运行时；原厂基底和现有十二槽源均不编辑。"""
import importlib.util
import json
from pathlib import Path
import re
import shutil
from stability import replace_exact, overlay, unified

HERE = Path(__file__).resolve().parent
FEATURE = HERE / 'dependencies/native12-combined'
FORMAT = HERE / 'dependencies/native24-format'


def load(path, name):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _sd_look_v6(text):
    text = replace_exact(text, '#define R5_LOOK_RECORD 2452u',
                         '#define R5_LOOK_RECORD_V4 2452u\n#define R5_LOOK_RECORD 2476u')
    return replace_exact(
        text,
        '    uint8_t grid_padding;\n};',
        '    uint8_t grid_padding;\n'
        '    uint16_t knee_mode, ygain0, knee_point, knee_slope;\n'
        '    uint8_t tune_mask;\n'
        '    int8_t tune_preset[8];\n'
        '    uint8_t ext_padding[3];\n'
        '};',
    )


def _boot_bank_v6(text):
    text = replace_exact(
        text,
        '    char name[32];',
        '    char name[24];\n'
        '    uint16_t knee_mode, ygain0, knee_point, knee_slope;',
    )
    return replace_exact(
        text,
        'struct r5_boot_bank {',
        '_Static_assert(sizeof(struct r5_boot_value)==2392u,"preserve 2392-byte compact wire ABI");\n'
        'struct r5_boot_bank {',
    )


def _codec_v6(text):
    # 在24槽原型上追加R5CUST6（2476B记录，兼容v4/v5/v6）及name[24..31]打包。
    text = replace_exact(
        text,
        "static const uint8_t magic5[8]={'R','5','C','U','S','T','5',0};",
        "static const uint8_t magic6[8]={'R','5','C','U','S','T','6',0};\n"
        "static const uint8_t magic5[8]={'R','5','C','U','S','T','5',0};\n"
        "static const int8_t tune_lo[8]={-9,-9,-9,0,-9,0,1,0};\n"
        "static const int8_t tune_hi[8]={9,9,9,9,9,9,5,9};",
    )
    text = replace_exact(
        text,
        'static uint32_t u32(const uint8_t *p) {',
        'static uint16_t u16(const uint8_t *p) {\n'
        '    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1]<<8));\n'
        '}\n'
        'static int knee_valid(uint16_t mode, uint16_t y0, uint16_t kp, uint16_t ks) {\n'
        '    if(mode<=1u)return (y0|kp|ks)==0u;\n'
        '    if(mode==2u)return y0>=256u && y0<=1024u && kp>=256u && kp<=4096u && ks>=256u && ks<=4096u;\n'
        '    return 0;\n'
        '}\n'
        'static int tune_preset_valid(uint8_t mask, const int8_t p[8]) {\n'
        '    unsigned i;\n'
        '    for(i=0;i<8;i++){\n'
        '        if(mask&(1u<<i)){if(p[i]<tune_lo[i] || p[i]>tune_hi[i])return 0;}\n'
        '        else if(p[i]!=0)return 0;\n'
        '    }\n'
        '    return 1;\n'
        '}\n'
        'static uint32_t u32(const uint8_t *p) {',
    )
    text = replace_exact(
        text,
        'static int valid_record(const uint8_t *p) {\n'
        '    unsigned i,g,k; uint32_t last=0;\n'
        '    if(u32(p)<1 || u32(p)>R5_LOOK_SLOTS || !valid_name(p+4,24) ||\n'
        '       !valid_name(p+28,64) || !zeros(p+2447,5)) return 0;',
        'static int valid_record(const uint8_t *p, uint32_t version) {\n'
        '    unsigned i,g,k; uint32_t last=0;\n'
        '    if(u32(p)<1 || u32(p)>R5_LOOK_SLOTS || !valid_name(p+4,24) ||\n'
        '       !valid_name(p+28,64)) return 0;\n'
        '    if(version==6u) {\n'
        '        if(p[2447] || !knee_valid(u16(p+2448),u16(p+2450),u16(p+2452),u16(p+2454)) ||\n'
        '           !tune_preset_valid(p[2456],(const int8_t *)(p+2457)) || !zeros(p+2465,11)) return 0;\n'
        '    } else if(!zeros(p+2447,5)) return 0;',
    )
    text = replace_exact(
        text,
        'static void decode_record(const uint8_t *p, struct r5_native_look *out) {',
        'static void decode_record(const uint8_t *p, uint32_t version, struct r5_native_look *out) {',
    )
    text = replace_exact(
        text,
        '    out->grid_padding=0;\n}',
        '    out->grid_padding=0;\n'
        '    out->knee_mode=0;out->ygain0=0;out->knee_point=0;out->knee_slope=0;\n'
        '    out->tune_mask=0;for(i=0;i<8;i++)out->tune_preset[i]=0;for(i=0;i<3;i++)out->ext_padding[i]=0;\n'
        '    if(version==6u) {\n'
        '        out->knee_mode=u16(p+2448);out->ygain0=u16(p+2450);\n'
        '        out->knee_point=u16(p+2452);out->knee_slope=u16(p+2454);\n'
        '        out->tune_mask=p[2456];for(i=0;i<8;i++)out->tune_preset[i]=(int8_t)p[2457+i];\n'
        '    }\n}',
    )
    text = replace_exact(
        text,
        '    uint32_t count,mask,found=0,previous=0,i,limit,version;',
        '    uint32_t count,mask,found=0,previous=0,i,limit,version,rec;',
    )
    text = replace_exact(
        text,
        '    count=u32(p+20);mask=u32(p+24);version=u32(p+8);limit=version==4?12u:24u;\n'
        '    if (((version!=4 || !equal(p,magic,8)) && (version!=5 || !equal(p,magic5,8))) || u32(p+12)!=R5_LOOK_HEADER || u32(p+16)!=n ||\n'
        '        count>limit || n!=R5_LOOK_HEADER+(size_t)count*R5_LOOK_RECORD ||',
        '    count=u32(p+20);mask=u32(p+24);version=u32(p+8);limit=version==4?12u:24u;rec=version==6?R5_LOOK_RECORD:R5_LOOK_RECORD_V4;\n'
        '    if (((version!=4 || !equal(p,magic,8)) && (version!=5 || !equal(p,magic5,8)) && (version!=6 || !equal(p,magic6,8))) || u32(p+12)!=R5_LOOK_HEADER || u32(p+16)!=n ||\n'
        '        count>limit || n!=R5_LOOK_HEADER+(size_t)count*rec ||',
    )
    text = replace_exact(
        text,
        '        const uint8_t *r=p+R5_LOOK_HEADER+(size_t)i*R5_LOOK_RECORD;\n'
        '        uint32_t slot=u32(r);\n'
        '        if (!valid_record(r) || slot>limit || slot<=previous) return R5_INVALID;',
        '        const uint8_t *r=p+R5_LOOK_HEADER+(size_t)i*rec;\n'
        '        uint32_t slot=u32(r);\n'
        '        if (!valid_record(r,version) || slot>limit || slot<=previous) return R5_INVALID;',
    )
    text = replace_exact(
        text,
        '        const uint8_t *r=p+R5_LOOK_HEADER+(size_t)i*R5_LOOK_RECORD;\n'
        '        decode_record(r,&out->look[u32(r)-1]);',
        '        const uint8_t *r=p+R5_LOOK_HEADER+(size_t)i*rec;\n'
        '        decode_record(r,version,&out->look[u32(r)-1]);',
    )
    text = replace_exact(
        text,
        '    if (!valid_name((const uint8_t *)look->short_name,24) || !valid_name((const uint8_t *)look->full_name,64) || !grid_valid(look)) return 0;',
        '    if (!valid_name((const uint8_t *)look->short_name,24) || !valid_name((const uint8_t *)look->full_name,64) || !grid_valid(look) ||\n'
        '        !knee_valid(look->knee_mode,look->ygain0,look->knee_point,look->knee_slope) ||\n'
        '        !tune_preset_valid(look->tune_mask,look->tune_preset) || !zeros(look->ext_padding,3)) return 0;',
    )
    text = replace_exact(
        text,
        '    unsigned slot,count=0,i,g,s,k;\n'
        '    size_t n,at;\n'
        '    uintptr_t source,target;\n'
        '    if (!set || !out || (set->valid_mask&~0xffffffu)) return 0;\n'
        '    for (slot=0;slot<R5_LOOK_SLOTS;slot++) if (set->valid_mask&(1u<<slot)) {\n'
        '        if (!valid_look(&set->look[slot])) return 0;\n'
        '        count++;\n'
        '    }\n'
        '    n=R5_LOOK_HEADER+(size_t)count*R5_LOOK_RECORD;',
        '    unsigned slot,count=0,i,g,s,k,has_ext=0,rec;\n'
        '    size_t n,at;\n'
        '    uintptr_t source,target;\n'
        '    if (!set || !out || (set->valid_mask&~0xffffffu)) return 0;\n'
        '    for (slot=0;slot<R5_LOOK_SLOTS;slot++) if (set->valid_mask&(1u<<slot)) {\n'
        '        const struct r5_native_look *lk=&set->look[slot];\n'
        '        if (!valid_look(lk)) return 0;\n'
        '        if (lk->knee_mode || lk->ygain0 || lk->knee_point || lk->knee_slope || lk->tune_mask) has_ext=1;\n'
        '        count++;\n'
        '    }\n'
        '    rec=has_ext?R5_LOOK_RECORD:R5_LOOK_RECORD_V4;\n'
        '    n=R5_LOOK_HEADER+(size_t)count*rec;',
    )
    text = replace_exact(
        text,
        '{unsigned v=(set->valid_mask&~4095u)?5u:4u;\n'
        '     const uint8_t *m=v==5?magic5:magic;\n'
        '     for(i=0;i<8;i++)out[i]=m[i];put32(out+8,v);}',
        '{unsigned v=has_ext?6u:((set->valid_mask&~4095u)?5u:4u);\n'
        '     const uint8_t *m=v==6?magic6:(v==5?magic5:magic);\n'
        '     for(i=0;i<8;i++)out[i]=m[i];put32(out+8,v);}',
    )
    text = replace_exact(
        text,
        '        for(i=0;i<1215;i++)r[1232+i]=((const uint8_t *)look->grid)[i];\n'
        '        at+=R5_LOOK_RECORD;',
        '        for(i=0;i<1215;i++)r[1232+i]=((const uint8_t *)look->grid)[i];\n'
        '        if(has_ext) {\n'
        '            put16(r+2448,(int16_t)look->knee_mode);put16(r+2450,(int16_t)look->ygain0);\n'
        '            put16(r+2452,(int16_t)look->knee_point);put16(r+2454,(int16_t)look->knee_slope);\n'
        '            r[2456]=look->tune_mask;\n'
        '            for(i=0;i<8;i++)r[2457+i]=(uint8_t)look->tune_preset[i];\n'
        '        }\n'
        '        at+=rec;',
    )
    text = replace_exact(text, 'sizeof(struct r5_native_look)==2444', 'sizeof(struct r5_native_look)==2464')
    text = replace_exact(text, 'sizeof(struct r5_look_set)==58660', 'sizeof(struct r5_look_set)==59140')
    return replace_exact(
        text,
        '    for(i=0;i<24;i++)out[i]=(uint8_t)v->short_name[i];',
        '    for(i=0;i<24;i++)out[i]=(uint8_t)v->short_name[i];\n'
        '    put16(out+24,(int16_t)v->knee_mode);put16(out+26,(int16_t)v->ygain0);\n'
        '    put16(out+28,(int16_t)v->knee_point);put16(out+30,(int16_t)v->knee_slope);',
    )


def _cp_transfer_v6(text):
    text = replace_exact(
        text,
        'static int s16(const uint8_t *p) {\n'
        '    unsigned v=(unsigned)p[0]|((unsigned)p[1]<<8);return v<32768?(int)v:(int)v-65536;\n'
        '}\n'
        'static int valid_name(const uint8_t *p) {\n'
        '    unsigned i=0,j,n;uint32_t cp,min;\n'
        '    if(!p[0])return 0;\n'
        '    while(i<32&&p[i]) {\n'
        '        unsigned a=p[i++];\n'
        '        if(a<128){if(a<32||a==127)return 0;continue;}\n'
        '        if(a>=0xc2&&a<=0xdf){n=1;cp=a&31u;min=128;}\n'
        '        else if(a>=0xe0&&a<=0xef){n=2;cp=a&15u;min=2048;}\n'
        '        else if(a>=0xf0&&a<=0xf4){n=3;cp=a&7u;min=65536;}\n'
        '        else return 0;\n'
        '        for(j=0;j<n;j++){if(i>=32||(p[i]&0xc0)!=0x80)return 0;cp=(cp<<6)|(p[i++]&63u);}\n'
        '        if(cp<min||cp>0x10ffffu||(cp>=0xd800&&cp<=0xdfff)||cp<=159)return 0;\n'
        '    }\n'
        '    if(i==32)return 0;\n'
        '    for(;i<32;i++)if(p[i])return 0;\n'
        '    return 1;\n'
        '}\n'
        '\n'
        'static int compact_valid(const uint8_t *p) {\n'
        '    if(!valid_name(p))return 0;',
        'static unsigned u16(const uint8_t *p) {\n'
        '    return (unsigned)p[0]|((unsigned)p[1]<<8);\n'
        '}\n'
        'static int s16(const uint8_t *p) {\n'
        '    unsigned v=u16(p);return v<32768?(int)v:(int)v-65536;\n'
        '}\n'
        'static int valid_name(const uint8_t *p) {\n'
        '    unsigned i=0,j,n;uint32_t cp,min;\n'
        '    if(!p[0])return 0;\n'
        '    while(i<24&&p[i]) {\n'
        '        unsigned a=p[i++];\n'
        '        if(a<128){if(a<32||a==127)return 0;continue;}\n'
        '        if(a>=0xc2&&a<=0xdf){n=1;cp=a&31u;min=128;}\n'
        '        else if(a>=0xe0&&a<=0xef){n=2;cp=a&15u;min=2048;}\n'
        '        else if(a>=0xf0&&a<=0xf4){n=3;cp=a&7u;min=65536;}\n'
        '        else return 0;\n'
        '        for(j=0;j<n;j++){if(i>=24||(p[i]&0xc0)!=0x80)return 0;cp=(cp<<6)|(p[i++]&63u);}\n'
        '        if(cp<min||cp>0x10ffffu||(cp>=0xd800&&cp<=0xdfff)||cp<=159)return 0;\n'
        '    }\n'
        '    if(i==24)return 0;\n'
        '    for(;i<24;i++)if(p[i])return 0;\n'
        '    return 1;\n'
        '}\n'
        '\n'
        'static int compact_valid(const uint8_t *p) {\n'
        '    if(!valid_name(p))return 0;\n'
        '    { unsigned m=u16(p+24),y=u16(p+26),kp=u16(p+28),ks=u16(p+30);\n'
        '      if(m>2u||(m<2u?(y|kp|ks):(y<256u||y>1024u||kp<256u||kp>4096u||ks<256u||ks>4096u)))return 0; }',
    )
    return text


def _custom_filter423_wave2_h(text):
    """3A.1: 撤除 24 份 Gamma 堆结构与 off[75][7] 扩展表，保留 24B view (含 gen_id) 并收口堆总量为 486352B。"""
    text = replace_exact(text, '#define R5_FILTER423_OFF_TABLE 77500u\n', '')
    text = replace_exact(
        text,
        'struct r5_filter423_view {\n uint32_t ready,bank,selected,table,route,normal_route;\n};',
        'struct r5_filter423_view {\n uint32_t ready,bank,selected,gen_id,reserved0,reserved1;\n};',
    )
    text = replace_exact(
        text,
        'static inline struct r5_native_gamma418 *r5_filter423_gamma(struct r5_boot_bank *b,unsigned n){\n'
        ' return (void *)((uintptr_t)b+(n?R5_FILTER423_EXTRA_GAMMA+(n-1u)*sizeof(struct r5_native_gamma418):57472u));\n'
        '}\n',
        '',
    )
    text = replace_exact(
        text,
        '_Static_assert(R5_FILTER423_OFF_TABLE+75u*7u*4u==R5_FILTER423_VIEWS,"off table adjacency");\n',
        '',
    )
    text = replace_exact(
        text,
        '_Static_assert(R5_FILTER423_EXTRA_GAMMA+23u*sizeof(struct r5_native_gamma418)==R5_FILTER423_ALLOCATION-4u,"extra Gamma ABI");',
        '_Static_assert(R5_FILTER423_ALLOCATION==486352u,"Wave2 zero-Gamma-copy heap ABI");',
    )
    return text


def _native_color_wave2(text):
    """3A.1 + 3A.2: 零堆 Gamma 三点劫持（含逐槽 Knee/YGain）+ 4.76 上游实时 3D LUT 接管与失效/清零。"""
    text = replace_exact(text, '#include "native_gamma.h"\n', '')
    text = replace_exact(
        text,
        'int r5_native418_publish(struct r5_boot_bank *b){\n'
        ' const uint32_t (*table)[7]=(const void *)0x107e968u;\n'
        ' const uint32_t (*route)[2]=(const void *)0x107eefcu;\n'
        ' uint32_t (*off)[7]=(void *)((uintptr_t)b+R5_FILTER423_OFF_TABLE);\n'
        ' unsigned n,k,j;\n'
        ' for(n=0;n<51;n++)for(k=0;k<7;k++)off[n][k]=table[n][k];\n'
        ' for(n=0;n<12;n++){\n'
        '  unsigned wire=((n<6?0x1f008860u:0x1a594693u)>>((n%6)*5))&31u;\n'
        '  unsigned a=route[wire][0],v=route[wire][1];\n'
        '  for(j=0;j<7;j++){off[51+2*n][j]=table[a][j==6?6:0];off[52+2*n][j]=j==6?table[v][6]:0;}\n'
        ' }\n'
        ' for(n=0;n<=24;n++){\n'
        '  struct r5_filter423_view *view=r5_filter423_view(b,n);\n'
        '  if(n&&!(b->expected_mask&(1u<<(n-1))))continue;\n'
        '  view->bank=(uint32_t)(uintptr_t)b;view->selected=n;\n'
        '  if(n){\n'
        '   struct r5_native_gamma418 *g=r5_filter423_gamma(b,n-1);\n'
        '   if(r5_native_gamma418_begin(g)||r5_native_gamma423_put(g,(const void *)b->value[n-1].gamma)||r5_native_gamma418_seal(g))return -1;\n'
        '   view->table=(uint32_t)(uintptr_t)g->table;view->route=(uint32_t)(uintptr_t)g->route;view->normal_route=(uint32_t)(uintptr_t)g->normal_route;\n'
        '  }else{view->table=(uint32_t)(uintptr_t)off;view->route=0x107eefcu;view->normal_route=0xdcc514u;}\n'
        '  view->ready=R5_FILTER423_MAGIC;\n'
        ' }\n'
        ' r5_grid422_prepare(b);\n'
        ' __atomic_store_n(&b->state,SEALED,__ATOMIC_RELEASE);return 0;\n'
        '}',
        '/* 0x1a396a0..0x1a396ff: 原生清零 BSS，存放实时 3D LUT 通道缓存与代次计数器。 */\n'
        'struct r5_grid_live_state { uint32_t built[4][3]; uint32_t gen_counter; };\n'
        '#define R5_GRID_LIVE ((struct r5_grid_live_state *)(uintptr_t)0x1a396a0u)\n'
        '#define R5_LIVE_FORCE_REBUILD (*(volatile uint8_t *)(uintptr_t)0x16bacb4u)\n'
        'static const struct r5_boot_value *gamma_active_val(const uint8_t *in, unsigned *is_movie){\n'
        ' const struct r5_filter423_view *view=r5_filter423_acquire();\n'
        ' const struct r5_boot_bank *b;unsigned sel,wire,row;\n'
        ' const uint32_t (*route)[2]=(const void *)0x107eefcu;\n'
        ' if(!in||!view||!(sel=view->selected)||sel>24u)return 0;\n'
        ' wire=*(const uint32_t *)(const void *)(in+0x0cu);\n'
        ' if(ordinal(wire)<0)return 0;\n'
        ' row=*(const uint32_t *)(const void *)(in+0x30u);\n'
        ' if(row==route[wire][0]){if(is_movie)*is_movie=0;}\n'
        ' else if(row==route[wire][1]){if(is_movie)*is_movie=1;}\n'
        ' else return 0;\n'
        ' b=(const void *)(uintptr_t)view->bank;\n'
        ' if(!b||b->state!=SEALED||b->received_mask!=b->expected_mask||!(b->expected_mask&(1u<<(sel-1u))))return 0;\n'
        ' return &b->value[sel-1u];\n'
        '}\n'
        'const uint8_t *r5_gamma_acquire_curve(const uint8_t *in){\n'
        ' const struct r5_boot_value *v=gamma_active_val(in,0);\n'
        ' return v?v->gamma:0;\n'
        '}\n'
        'void r5_gamma_apply_knee(uint32_t mode_flag, const uint8_t *in, uint8_t *out_desc){\n'
        ' unsigned is_movie=0,col,st_row;\n'
        ' const struct r5_boot_value *v;\n'
        ' const uint32_t (*table)[7]=(const void *)0x107e968u;\n'
        ' const uint32_t (*route)[2]=(const void *)0x107eefcu;\n'
        ' uint32_t st_rec_va,y0,kp,ks,m34;\n'
        ' if(!in||!out_desc)return;\n'
        ' /* 与 0x41363c 强制 Gamma 判定保持一致：处于强制覆盖态且未被描述符否决时不改写 Knee。 */\n'
        ' { uint8_t dbg=*(const volatile uint8_t *)(uintptr_t)0x19d131cu;\n'
        '   unsigned forced=(mode_flag==0u&&dbg==1u)||(mode_flag==1u&&dbg==2u&&!in[0x4cu])||(mode_flag==1u&&dbg==3u&&in[0x4cu]==1u);\n'
        '   if(forced&&in[0x4du]!=1u)return; }\n'
        ' v=gamma_active_val(in,&is_movie);\n'
        ' if(!v)return;\n'
        ' col=in[0x38u];\n'
        ' st_row=route[0][is_movie?1u:0u];\n'
        ' st_rec_va=(col<7u)?table[st_row][col==6u?6u:0u]:0u;\n'
        ' if(!st_rec_va)st_rec_va=table[0][6];\n'
        ' { const uint32_t *st=(const void *)(uintptr_t)(st_rec_va+0x228u);\n'
        '   y0=st[0];kp=st[1];ks=st[2];m34=st[3]; }\n'
        ' if(v->knee_mode==1u){y0=0u;kp=0u;ks=0u;}\n'
        ' else if(v->knee_mode==2u){\n'
        '  y0=(uint32_t)(uintptr_t)&v->ygain0;\n'
        '  kp=(uint32_t)(uintptr_t)&v->knee_point;\n'
        '  ks=(uint32_t)(uintptr_t)&v->knee_slope;\n'
        ' }\n'
        ' { uint32_t *dst=(void *)(out_desc+0x28u);\n'
        '   dst[0]=y0;dst[1]=kp;dst[2]=ks;dst[3]=m34; }\n'
        '}\n'
        'int r5_native418_publish(struct r5_boot_bank *b){\n'
        ' unsigned n;\n'
        ' uint32_t gen=__atomic_add_fetch(&R5_GRID_LIVE->gen_counter,1u,__ATOMIC_RELAXED);\n'
        ' if(!gen)gen=__atomic_add_fetch(&R5_GRID_LIVE->gen_counter,1u,__ATOMIC_RELAXED);\n'
        ' for(n=0;n<=24;n++){\n'
        '  struct r5_filter423_view *view=r5_filter423_view(b,n);\n'
        '  if(n&&!(b->expected_mask&(1u<<(n-1))))continue;\n'
        '  view->bank=(uint32_t)(uintptr_t)b;view->selected=n;view->gen_id=gen;\n'
        '  view->reserved0=0;view->reserved1=0;view->ready=R5_FILTER423_MAGIC;\n'
        ' }\n'
        ' r5_grid422_prepare(b);\n'
        ' __atomic_store_n(&b->state,SEALED,__ATOMIC_RELEASE);return 0;\n'
        '}\n'
        'static unsigned grid_camera(const uint8_t *root){\n'
        ' return ((unsigned (*)(uint32_t,unsigned))(uintptr_t)0x415161u)(*(const uint32_t *)(const void *)(root+0x1ecu),root[3]);\n'
        '}\n'
        'static unsigned grid_level(const uint8_t *root){return root[0x2fu]<=7u?root[0x2fu]:0u;}\n'
        'static uint32_t grid_live_key(const struct r5_filter423_view *view,unsigned level){\n'
        ' return ((view->gen_id&0xffffffu)<<8u)|((view->selected&31u)<<3u)|(level&7u);\n'
        '}\n'
        'static const struct r5_boot_value *grid_live_active(const uint32_t *w,const struct r5_filter423_view **out_view){\n'
        ' const uint8_t *root=(const void *)(uintptr_t)w[0],*env=(const void *)(uintptr_t)w[1];\n'
        ' const struct r5_filter423_view *view=r5_filter423_acquire();\n'
        ' const struct r5_boot_value *v;\n'
        ' if(!view||root[0x36u]||env[6u]>1u)return 0;\n'
        ' v=selected_mode(w,env[0x25u],1,view);\n'
        ' if(v&&out_view)*out_view=view;\n'
        ' return v;\n'
        '}\n'
        'unsigned r5_grid_live_source(const uint32_t *w,const uint32_t *out){\n'
        ' const uint8_t *root=(const void *)(uintptr_t)w[0];\n'
        ' unsigned index=((const uint8_t *)(uintptr_t)out[4])[0xbu];\n'
        ' if(root[1u]||index>=3u||grid_camera(root)>=4u)return 0;\n'
        ' return grid_live_active(w,0)!=0;\n'
        '}\n'
        'unsigned r5_grid_live_changed(const uint32_t *w,const uint32_t *out){\n'
        ' unsigned changed=((unsigned (*)(const uint32_t *,const uint32_t *))(uintptr_t)0x231235u)(w,out);\n'
        ' const uint8_t *root=(const void *)(uintptr_t)w[0];\n'
        ' unsigned index=((const uint8_t *)(uintptr_t)out[4])[0xbu],camera=grid_camera(root);\n'
        ' const struct r5_filter423_view *view=0;\n'
        ' uint32_t built;\n'
        ' if(camera>=4u||index>=3u)return changed;\n'
        ' built=__atomic_load_n(&R5_GRID_LIVE->built[camera][index],__ATOMIC_RELAXED);\n'
        ' if(!grid_live_active(w,&view))return built||changed;\n'
        ' return grid_live_key(view,grid_level(root))!=built||R5_LIVE_FORCE_REBUILD;\n'
        '}\n'
        'void r5_grid_live_build(const uint32_t *w,const uint32_t *out){\n'
        ' const uint8_t *root=(const void *)(uintptr_t)w[0],*env=(const void *)(uintptr_t)w[1];\n'
        ' uint8_t *history=(void *)(uintptr_t)out[3];\n'
        ' unsigned index=((const uint8_t *)(uintptr_t)out[4])[0xbu],camera=grid_camera(root);\n'
        ' uintptr_t base=*(const uint32_t *)(const void *)(history+0x6b0u);\n'
        ' void *table=(base&&index<3u)?(void *)(base+index*1620u):0;\n'
        ' const struct r5_filter423_view *view=0;\n'
        ' const struct r5_boot_value *v=(camera<4u&&table)?grid_live_active(w,&view):0;\n'
        ' if(v){\n'
        '  const struct r5_boot_bank *b=(const void *)(uintptr_t)view->bank;\n'
        '  const struct r5_grid422 *g=(const void *)((uintptr_t)b+R5_GRID422_OFFSET);\n'
        '  unsigned n=view->selected-1u;\n'
        '  if(__atomic_load_n(&g->ready,__ATOMIC_ACQUIRE)==R5_GRID422_MAGIC&&(g->mask&(1u<<n))){\n'
        '   unsigned level=grid_level(root),cls=(level>=1u&&level<=7u)?(level-1u):7u;\n'
        '   if(history[0x27u]==4u)R5_LIVE_FORCE_REBUILD=0;\n'
        '   ((void *(*)(void *,const void *,uint32_t))(uintptr_t)0x5f51bcu)(table,g->packed[n][cls],1620u);\n'
        '   __atomic_store_n(&R5_GRID_LIVE->built[camera][index],grid_live_key(view,level),__ATOMIC_RELEASE);\n'
        '   { volatile struct r5_grid_diag *d=(void *)((uintptr_t)b+81244u);\n'
        '     d->selected_mask|=1u<<n;d->built_mask|=1u<<n;d->build_calls++;d->last_reason=0;d->last_slot=n+1u; }\n'
        '   return;\n'
        '  }\n'
        ' }\n'
        ' ((void (*)(const uint32_t *,const uint32_t *))(uintptr_t)0x231655u)(w,out);\n'
        ' if(camera<4u&&index<3u&&__atomic_load_n(&R5_GRID_LIVE->built[camera][index],__ATOMIC_RELAXED)){\n'
        '  if(table&&env[6u]==1u)((void *(*)(void *,const void *,uint32_t))(uintptr_t)0x5f51bcu)(table,history+0x5cu,1620u);\n'
        '  __atomic_store_n(&R5_GRID_LIVE->built[camera][index],0u,__ATOMIC_RELAXED);\n'
        ' }\n'
        '}\n'
        'void r5_grid_live_reset_built(void){\n'
        ' ((void *(*)(void *,uint32_t))(uintptr_t)0x5f58b0u)(R5_GRID_LIVE->built,sizeof(R5_GRID_LIVE->built));\n'
        ' __atomic_thread_fence(__ATOMIC_RELEASE);\n'
        '}\n'
        'void *r5_grid_live_reset(void *dst,uint32_t size){\n'
        ' r5_grid_live_reset_built();\n'
        ' return ((void *(*)(void *,uint32_t))(uintptr_t)0x5f58b0u)(dst,size);\n'
        '}\n'
        'void r5_grid420_uploaded_sram(const void *port,const void *arg1){\n'
        ' ((void (*)(const void *,const void *))(uintptr_t)0x757069u)(port,arg1);\n'
        ' const struct r5_filter423_view *view=r5_filter423_acquire();\n'
        ' if(!view||!arg1)return;\n'
        ' { uintptr_t b=view->bank,t=*(const uint32_t *)(const void *)((const uint8_t *)arg1+4u);\n'
        '   uintptr_t p_lo=b+R5_GRID422_OFFSET+8u,p_hi=p_lo+24u*8u*1620u,r_hi=b+R5_FILTER423_ALLOCATION;\n'
        '   uint32_t photo_key=0u;\n'
        '   if(t>=p_lo&&t<p_hi){\n'
        '    uint32_t off=(uint32_t)(t-p_lo),slot_i=0u,cls=0u;\n'
        '    while(off>=12960u){off-=12960u;slot_i++;__asm__ volatile("":"+r"(off));}\n'
        '    while(off>=1620u){off-=1620u;cls++;__asm__ volatile("":"+r"(off));}\n'
        '    unsigned lv=cls<7u?cls+1u:0u;\n'
        '    photo_key=((view->gen_id&0xffffffu)<<8u)|(((slot_i+1u)&31u)<<3u)|(lv&7u);\n'
        '   }else if(t>=p_hi&&t<r_hi){photo_key=0xffffffffu;}\n'
        '   if(photo_key){\n'
        '    unsigned cam=((unsigned (*)(const void *))(uintptr_t)0x25df9du)(port),i;\n'
        '    if(cam<4u)for(i=0;i<3u;i++)\n'
        '     if(__atomic_load_n(&R5_GRID_LIVE->built[cam][i],__ATOMIC_RELAXED)!=photo_key)\n'
        '      __atomic_store_n(&R5_GRID_LIVE->built[cam][i],0u,__ATOMIC_RELAXED);\n'
        '   }\n'
        ' }\n'
        '}',
    )
    # 实时取景路径（!root[1] && index < 3 && env[6] <= 1）由 4.76 上游 live 钩子完整接管，
    # r5_grid422_controller 不再二次覆盖实时缓冲，仅保留静态拍照与 index==3 直传。
    text = replace_exact(
        text,
        ' if(!route||!b||index>3||(index==3&&env[6]!=1&&\n'
        '    !(root[1]==1&&env[0xc]==6&&!env[6])))return;',
        ' if(!route||!b||(!root[1]&&index<3&&env[6]<=1)||index>3||(index==3&&env[6]!=1&&\n'
        '    !(root[1]==1&&env[0xc]==6&&!env[6])))return;',
    )
    return text


GAMMA_GRID_GATES_S = r'''.syntax unified
.thumb
.arch armv7-a
.section .text.r5_gamma_inner,"ax",%progbits
.balign 4
.global r5_gamma_inner
.thumb_func
r5_gamma_inner:
 push {r4,lr}
 sub sp,sp,#16
 push {r0-r3}
 mov r0,r1
 bl r5_gamma_acquire_curve
 str r0,[sp,#16]
 pop {r0-r3}
 bl .Lgamma_inner_orig
 add sp,sp,#16
 pop {r4,pc}
.thumb_func
.Lgamma_inner_orig:
 push {r4-r7,lr}
 add r7,sp,#12
 ldr pc,=0x413641
 .ltorg

.section .text.r5_gamma_ordinate,"ax",%progbits
.balign 4
.global r5_gamma_ordinate
.thumb_func
r5_gamma_ordinate:
 ldr r0,[r7,#8]
 cbz r0,3f
 mrs r1,APSR
 cmp r2,#1
 bne 1f
 cmp r6,#1
 bne 2f
1:
 mov r3,r0
2:
 msr APSR_nzcvqg,r1
3:
 str r3,[sp,#0x2c]
 add r0,sp,#0x10
 ldr pc,=0x4138f1
 .ltorg

.section .text.r5_gamma_commit,"ax",%progbits
.balign 4
.global r5_gamma_commit
.thumb_func
r5_gamma_commit:
 push {r4,r5,r6,r7,lr}
 mov r4,r0
 mov r5,r1
 mov r6,r3
 bl .Lgamma_commit_orig
 mov r7,r0
 mov r0,r4
 mov r1,r5
 mov r2,r6
 bl r5_gamma_apply_knee
 mov r0,r7
 pop {r4,r5,r6,r7,pc}
.thumb_func
.Lgamma_commit_orig:
 push {r4-r7,lr}
 add r7,sp,#12
 ldr pc,=0x413df5
 .ltorg

.section .text.r5_grid_live_source_gate,"ax",%progbits
.balign 4
.global r5_grid_live_source_gate
.thumb_func
r5_grid_live_source_gate:
 push {r0-r3,r12,lr}
 mov r0,r9
 mov r1,r8
 bl r5_grid_live_source
 cmp r0,#0
 beq 1f
 pop {r0-r3,r12,lr}
 movs r0,#2
 movs r1,#1
 movs r2,#0
 str.w r2,[r5,#0x184]
 ldr pc,=0x230eeb
1:
 pop {r0-r3,r12,lr}
 cmp r2,#0
 str.w r2,[r5,#0x184]
 ldr pc,=0x230ee7
 .ltorg

.section .text.r5_grid_fixed_reset_gate,"ax",%progbits
.balign 4
.global r5_grid_fixed_reset_gate
.thumb_func
r5_grid_fixed_reset_gate:
 push {r0-r3,r12,lr}
 mrs r12,apsr
 push {r4,r12}
 bl r5_grid_live_reset_built
 pop {r4,r12}
 msr APSR_nzcvqg,r12
 pop {r0-r3,r12,lr}
 movw r0,#0x7f98
 ldr pc,=0xaacfa5
 .ltorg
'''


def _build_cp_wave2(text):
    """3A.1 + 3A.2: RX 移至 0x1195080，撤除 getter_gates 与 native_gamma.c，接入 Gamma 3 点 + 3D LUT 上游 8 点。"""
    text = replace_exact(text, 'BASE=0x108000;RX=0x1195270', 'BASE=0x108000;RX=0x1195080')
    text = replace_exact(
        text,
        "for src in [OUT/'cp_stage413_probe.c',OUT/'cp_stage413_gate.S',OUT/'cp_transfer.c',OUT/'custom_filter423.c',OUT/'native_color.c',OUT/'grid_observe.S',OUT/'cc1_gate.S',OUT/'b13_gate.S',WORK/'gamma/native_gamma.c']:",
        "for src in [OUT/'cp_stage413_probe.c',OUT/'cp_stage413_gate.S',OUT/'cp_transfer.c',OUT/'custom_filter423.c',OUT/'native_color.c',OUT/'grid_observe.S',OUT/'cc1_gate.S',OUT/'b13_gate.S',OUT/'gamma_grid_gates.S']:",
    )
    text = replace_exact(
        text,
        "for at,expected in [(0x230ee0,'002ac5f88421'),(0x230f0a,'00e0'),(0x230f0c,'bcb14846'),(0x2312f0,'002565e1'),(0x230f62,'4ff61450')]:\n"
        "  assert raw[at-BASE:at-BASE+len(bytes.fromhex(expected))].hex()==expected",
        "for at,expected in [(0x230f0a,'00e0'),(0x230f0c,'bcb14846'),(0x2312f0,'002565e1'),(0x230f62,'4ff61450')]:\n"
        "  assert raw[at-BASE:at-BASE+len(bytes.fromhex(expected))].hex()==expected\n"
        " assert raw[0x230ee0-BASE:0x230ee6-BASE]==bytes.fromhex('002ac5f88421');patch(0x230ee0-BASE,bw(0x230ee0,sy['r5_grid_live_source_gate']&~1)+bytes.fromhex('00bf'),'4.76 live grid source gate')",
    )
    text = replace_exact(
        text,
        " assert raw[0x71d6cc-BASE:0x71d6d0-BASE]==bytes.fromhex('352b10d1');patch(0x71d6cc-BASE,bw(0x71d6cc,sy['r5_native418_b13_gate']&~1),'Selected BW/SE full block13; original identity fallback')\n"
        " gm=json.loads((WORK/'gamma/getter_build423/gates.json').read_text());gcode=(WORK/'gamma/getter_build423/gates.bin').read_bytes();gva=int(gm['RX'],16)\n"
        " assert gm['schema']=='r5-native-gamma423-view-gates/1','FixedBSS getter forbidden: overlaps page table'\n"
        " assert gva+len(gcode)<=RX;assert raw[gva-BASE:gva-BASE+len(gcode)]==bytes(len(gcode));patch(gva-BASE,gcode,'Dynamic heap Gamma table getter, sealed common ready')\n"
        " for p in gm['patches']:\n"
        "  at=p['offset'];assert raw[at:at+len(bytes.fromhex(p['before']))]==bytes.fromhex(p['before']);patch(at,bytes.fromhex(p['after']),p.get('reason','Gamma getter/bounds'))",
        " assert raw[0x71d6cc-BASE:0x71d6d0-BASE]==bytes.fromhex('352b10d1');patch(0x71d6cc-BASE,bw(0x71d6cc,sy['r5_native418_b13_gate']&~1),'Selected BW/SE full block13; original identity fallback')\n"
        " # 3A.1: Gamma 三点劫持（0x41363c / 0x4138ec / 0x413df0），取代原 11 处 MOVT 与 5 处 BOUNDS\n"
        " for at,before,sym,reason in [\n"
        "  (0x41363c,'f0b503af','r5_gamma_inner','3A.1 Gamma inner acquire'),\n"
        "  (0x4138ec,'0b9304a8','r5_gamma_ordinate','3A.1 Gamma ordinate swap'),\n"
        "  (0x413df0,'f0b503af','r5_gamma_commit','3A.1 Gamma commit per-slot Knee/YGain'),\n"
        "  (0xaacfa0,'47f69870','r5_grid_fixed_reset_gate','3A.2 Live grid fixed reset'),\n"
        " ]:\n"
        "  assert raw[at-BASE:at-BASE+4]==bytes.fromhex(before);patch(at-BASE,bw(at,sy[sym]&~1),reason)\n"
        " # 3A.2: 4.76 上游实时 3D LUT 变更/填表/SRAM 失效/重置 7 处 BL\n"
        " for at,before,sym,reason in [\n"
        "  (0x231130,'00f080f8','r5_grid_live_changed','3A.2 live changed #1'),\n"
        "  (0x231202,'00f017f8','r5_grid_live_changed','3A.2 live changed #2'),\n"
        "  (0x231152,'00f07ffa','r5_grid_live_build','3A.2 live build #1'),\n"
        "  (0x231210,'00f020fa','r5_grid_live_build','3A.2 live build #2'),\n"
        "  (0x415020,'42f322f8','r5_grid420_uploaded_sram','3A.2 SRAM upload invalidate'),\n"
        "  (0x7196dc,'dcf6e8e8','r5_grid_live_reset','3A.2 live reset #1'),\n"
        "  (0x719736,'dcf6bce8','r5_grid_live_reset','3A.2 live reset #2'),\n"
        " ]:\n"
        "  assert raw[at-BASE:at-BASE+4]==bytes.fromhex(before);patch(at-BASE,bl(at,sy[sym]),reason)",
    )
    text = replace_exact(
        text,
        "source_paths.update([Path(__file__),WORK/'gamma/getter_gates.py',WORK/'gamma/getter_build423/gates.json',WORK/'gamma/getter_build423/gates.bin'])",
        "source_paths.update([Path(__file__),OUT/'gamma_grid_gates.S'])",
    )
    text = replace_exact(text, 'heap_bytes=589304', 'heap_bytes=486352')
    text = replace_exact(text, 'Gamma_context_bytes=4476', 'Gamma_context_bytes=0')
    text = replace_exact(text, "'Gamma_context_bytes':4476", "'Gamma_context_bytes':0")
    text = replace_exact(text, "'sixteen_generation_maximum_bytes':9428864", "'sixteen_generation_maximum_bytes':7781632")
    return text


def derive(work):
    source = FEATURE / 'upstream/firmware/r5/src'
    checker = load(FEATURE / 'build.py', 'native24_source_checker')
    checker.check_upstream(FEATURE / 'upstream')
    prototype = load(FORMAT / 'prepare.py', 'native24_codec_source')
    frozen = FORMAT / 'verification/2026-11-03-01/source/prepare.py'
    if prototype.sha(frozen) != prototype.sha(FORMAT / 'prepare.py'):
        raise ValueError('008编解码原型源已漂移')
    shutil.copytree(source, work)
    changes = []
    match_contract = json.loads((HERE / 'derive-matches.json').read_text())
    expected_matches = {(row['path'], row['before']): row['count'] for row in match_contract}

    def write(name, transform):
        path = work / name
        before = path.read_text()
        after = transform(before)
        if before == after:
            raise ValueError('派生未发生变化：' + name)
        path.write_text(after)
        import hashlib
        changes.append({'path': name, 'before_sha256': hashlib.sha256(before.encode()).hexdigest(),
                        'base_sha256': checker.sha(source / name), 'after_sha256': checker.sha(path)})

    def substitutions(name, pairs):
        def change(text):
            for before, after in pairs:
                text = replace_exact(text, before, after, expected_matches[(name, before)])
            return text
        write(name, change)

    substitutions('import/sd_native_look.h', [('#define R5_LOOK_SLOTS 12u', '#define R5_LOOK_SLOTS 24u')])
    write('import/sd_native_look.h', _sd_look_v6)
    write('import/r5_boot_bank.h', _boot_bank_v6)
    write('import/r5_stage410_codec.c', lambda text: _codec_v6(prototype.codec24(text)))
    write('import/r5_filter_selection423.c', prototype.selection24)
    substitutions('import/r5_filter_names423.c', [('[16][12]', '[16][24]'), ('4095u', '0xffffffu'),
                                              ('i<12;', 'i<24;'), ('number>12', 'number>24')])
    substitutions('import/r5_filter_runtime423.c', [('4095u', '0xffffffu'), ('n>12', 'n>24'), ('n<=12', 'n<=24')])
    # 选择包独立版本与magic；机内旧选择文件的格式兼容不依赖线协议。
    substitutions('import/r5_filter_selection423.h', [('0x53463552u', '0x54463552u')])
    substitutions('import/r5_filter_selection423.c', [('p[1]=1;', 'p[1]=2;'), ('p[1]!=1', 'p[1]!=2')])
    substitutions('import/r5_custom_filter423.h', [('48796u', '77500u'), ('50896u', '79600u'),
        ('301840u', '486352u'), ('522152u', '486352u'), ('0x53463552u', '0x54463552u'),
        (':28768u', ':57472u'), ('+13u*', '+25u*'), ('<=51780u', '<=80200u'), ('+11u*', '+23u*')])
    write('import/r5_custom_filter423.h', _custom_filter423_wave2_h)
    substitutions('import/r5_grid422.h', [('52352u', '81344u'), ('SLOTS 12u', 'SLOTS 24u'),
                                       ('207880u', '392392u'), ('301840u', '486352u')])
    for name in ('import/r5_stage413_transfer_core.c', 'cp/cp_transfer.c'):
        substitutions(name, [('4095u', '0xffffffu'), ('<=12', '<=24'),
            ('return 13;', 'return 25;'), ('==13', '==25'), ("p[7]=='X'", "p[7]=='5'"),
            ("p[7]='X'", "p[7]='5'"), ('p[1]=3;', 'p[1]=4;'), ('p[1]!=3', 'p[1]!=4')])
    substitutions('cp/cp_transfer.c', [('>12', '>24')])
    write('cp/cp_transfer.c', _cp_transfer_v6)
    (work / 'cp/gamma_grid_gates.S').write_text(GAMMA_GRID_GATES_S)
    substitutions('import/r5_stage413_transfer.c', [('4095u', '0xffffffu'), ('3000u', '6000u'), ('poll<40', 'poll<80'),
                                                  ('poll==39', 'poll==79'), ('s->sends>=14', 's->sends>=28')])
    substitutions('import/r5_stage413_probe.c', [('4095u', '0xffffffu'), ("p[7]=='2'", "p[7]=='3'"),
        ("p[7]='2'", "p[7]='3'"), ('p[1]=1;', 'p[1]=2;'), ('p[1]!=1', 'p[1]!=2'),
        ('0x420', '0x524'), ('28768u', '57472u')])
    substitutions('cp/r5_stage413_probe.h', [('VERSION 1u', 'VERSION 2u'), ('0x32503552u', '0x33503552u'),
                                           ('0x420u', '0x524u'), ('28768u', '57472u')])
    substitutions('cp/cp_stage413_probe.c', [('28768u', '57472u'), ('52252u', '81244u'),
        ('52348u', '81340u'), ('4095u', '0xffffffu'), ('i<12;', 'i<24;'), ('p[1]==3', 'p[1]==4'),
        ('put(reply,12,0x420)', 'put(reply,12,0x524)')])
    substitutions('cp/custom_filter423.c', [('selected>12', 'selected>24'), ('28768u', '57472u'),
                                           ('p[1]!=1', 'p[1]!=2')])
    substitutions('cp/native_color.c', [('selected>12', 'selected>24'), ('n<=12;', 'n<=24;'),
        ('n<12;n++)if(b->expected_mask', 'n<24;n++)if(b->expected_mask'), ('52252u', '81244u')])
    write('cp/native_color.c', _native_color_wave2)
    substitutions('import/r5_grid420_log.c', [('selected<=12', 'selected<=24'), ('0x420', '0x524')])
    substitutions('import/build_ap_module.py', [('memory<=196608', 'memory<=327680'),
        ("'-fno-stack-protector'", "'-fno-stack-protector','-fstack-usage'")])
    substitutions('cp/build_cp.py', [("'-Oz','-fno-jump-tables'", "'-Oz','-fno-jump-tables'"), ('522152', '589304'),
        ('52352', '81344'), ('52360', '81352'), ('155520', '311040'), ('207880', '392392'),
        ('207888', '392400'), ('301840', '486352'), ('28768', '57472'), ('[0,12]', '[0,24]'),
        ('view_offset\':50896', 'view_offset\':79600'), ('\'views\':13', '\'views\':25'),
        ('48796', '77500'), ('8354432', '9428864')])
    write('cp/build_cp.py', lambda text: _build_cp_wave2(replace_exact(
        replace_exact(text, '20028', '4476', 2),
        "'Gamma_native_record_groups':10",
        "'Gamma_native_record_groups':0",
    )))
    # 私有旧入口不注册，但其兼容回调仍保持有界，避免残留旧编号解释错误。
    substitutions('menu_research/r5_filter_menu423.h', [('ROW_COUNT 13u', 'ROW_COUNT 25u')])
    substitutions('menu_research/r5_filter_page425.c', [('list[13]', 'list[25]'), ('i<=12', 'i<=24'),
        ('selected>12', 'selected>24'), ('g.focus>12', 'g.focus>24'), ('i<13;', 'i<25;'), ('n==12', 'n==24'),
        ('if(!owned(c))return', 'if(event==0x20f0001u && owned(c))return 1;\n if(!owned(c))return')])
    # 字体函数直接链接，源绑定的私有字符串回调无需固定旧函数地址。
    font = replace_exact((FEATURE / 'menu-font.c').read_text(), 'font_dlsym', 'r5_stage411_dlsym', 9)
    font = replace_exact(font, 'original_string', 'name_char', 2)
    (work / 'import/r5_font425.c').write_text(font)
    substitutions('menu_research/r5_filter_menu423.c', [('extern void name_char(void *,const char *);',
        'extern void name_char(void *,const char *);\nextern void native12_menu_font(void *,const char *);'),
        ('if(s)name_char(sprite,s);', 'if(s)native12_menu_font(sprite,s);')])
    overlay(work, changes)
    return changes


def unified_source():
    current = FEATURE / 'unified-look.c'
    # 派生后的完整前像由 unified() 的固定摘要检查，避免依赖已清理的历史副本。
    text = current.read_text()
    pairs = [('#define COUNT 12u', '#define COUNT 24u'), ('n12_rows[31]', 'n12_rows[43]'),
             ('selector<31', 'selector<43'), ('+16*phase', '+32*phase'), ('n=code&15', 'n=code&31'),
             ('code>=80', 'code>=160'), ('code>>4', 'code>>5'), ('<=31)', '<=43)')]
    for before, after in pairs:
        count = next(row['count'] for row in json.loads((HERE / 'derive-matches.json').read_text())
                     if row['path']=='unified-look.c' and row['before']==before)
        text = replace_exact(text, before, after, count)
    return unified(text)

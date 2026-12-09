#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <initializer_list>

namespace early_contract {
inline uint32_t u32(const uint8_t* p) { uint32_t v; std::memcpy(&v,p,4); return v; }
inline size_t count(const uint8_t* code,size_t size,std::initializer_list<uint8_t> pattern) {
    size_t hits=0;
    for(size_t i=0;i+pattern.size()<=size;++i)
        if(!std::memcmp(code+i,pattern.begin(),pattern.size()))++hits;
    return hits;
}
inline bool field(const uint8_t* code,size_t size,std::initializer_list<uint8_t> prefix,uint32_t offset) {
    size_t hits=0;
    for(size_t i=0;i+prefix.size()+4<=size;++i)
        if(!std::memcmp(code+i,prefix.begin(),prefix.size()) && u32(code+i+prefix.size())==offset)++hits;
    return hits==1;
}
struct Layout {
    uint32_t scene=0, in_flight=0, rate=0, task_scene=0, task_frame=0, task_one=0, task_slot=0, task=0;
    uintptr_t drain=0;
    bool double_tick=false;
};
// The 8 / 9 bytes at the submit's return: "cmp byte [sim + 0xa68], 0" through r15 (original) or r12 (1.15.28).
inline bool async_mode(const uint8_t* code,size_t size) {
    const uint8_t expected[]={0x41,0x80,0xbf,0x68,0x0a,0,0,0};
    const uint8_t expected_r12[]={0x41,0x80,0xbc,0x24,0x68,0x0a,0,0,0};
    return (size>=sizeof expected && !std::memcmp(code,expected,sizeof expected)) ||
           (size>=sizeof expected_r12 && !std::memcmp(code,expected_r12,sizeof expected_r12));
}
inline bool descriptor_sane(const Layout& l) {
    auto in=[&](uint32_t v){return v>l.scene && v<l.scene+0x1000;};
    if(!in(l.in_flight)||!in(l.rate)||!in(l.task_scene)||!in(l.task)||(l.task_scene&7)||(l.task&7))return false;
    return l.task_scene==l.rate+8 && l.task_frame==l.task_scene+8 && l.task_one==l.task_frame+8 &&
           l.task_slot==l.task_one+8 && (l.in_flight<l.rate || l.in_flight>=l.task_slot+8) && l.task<l.rate;
}
inline bool decode(const uint8_t* code,size_t size,uintptr_t base,uintptr_t submit,Layout& result) {
    if(size<128 || size>2048)return false;
    if(std::memcmp(code,"\x84\xc0\x0f\x84",4))return false;
    if(std::memcmp(code+0x1a,"\x48\x81\xc3",3))return false;
    const uint32_t scene=u32(code+0x1d);
    if(scene<0x100 || scene>0x100000 || (scene&7))return false;
    if(code[size-5]!=0xe8)return false;
    int32_t relative=0;std::memcpy(&relative,code+size-4,4);
    if(base+size+relative!=submit)return false;
    // Queue header, executor ABI and queue-clear address preparation.
    if(count(code,size,{0x39,0x43,0x40})!=1 || count(code,size,{0x8b,0x43,0x3c})!=1 ||
       count(code,size,{0xf7,0x73,0x38})!=1 || count(code,size,{0x48,0x8b,0x43,0x30})!=1 ||
       count(code,size,{0x4c,0x8b,0x40,0x08})!=1 || count(code,size,{0x48,0x8d,0x4b,0x30})!=1)return false;
    if(!field(code,size,{0x41,0x8b,0x95},0x33c) ||
       !field(code,size,{0xf3,0x0f,0x10,0x80},0x90) ||
       !field(code,size,{0x41,0x83,0x87},0xca4) ||
       !field(code,size,{0x41,0x8b,0x9f},0xc98) ||
       !field(code,size,{0x41,0x8b,0xb7},0xc94))return false;
    // The unrolled and scalar loops each load these two fields.
    if(count(code,size,{0x45,0x8b,0x97,0x90,0x0c,0,0})!=2 ||
       count(code,size,{0x4d,0x8b,0x9f,0x88,0x0c,0,0})!=2 ||
       count(code,size,{0xf3,0x41,0x0f,0x10,0x87,0xa0,0x0c,0,0})!=2)return false;
    // Every descriptor write used by launch_early is checked independently.
    if(!field(code,size,{0xc6,0x82},scene+0x3b8) ||
       !field(code,size,{0xf3,0x0f,0x11,0x82},scene+0x2a8) ||
       !field(code,size,{0x48,0x8d,0x82},scene) ||
       !field(code,size,{0x48,0x89,0x82},scene+0x2b0) ||
       !field(code,size,{0x48,0x89,0x82},scene+0x2b8) ||
       !field(code,size,{0x89,0x82},scene+0x2c0) ||
       !field(code,size,{0x48,0x8d,0x8a},scene+0x2c8) ||
       !field(code,size,{0x48,0x81,0xc2},scene+0x1f0))return false;
    // Verify literal 1, not merely the location of the flag writes.
    bool flag=false;
    for(size_t i=0;i+7<=size;++i)
        if(code[i]==0xc6 && code[i+1]==0x82 && u32(code+i+2)==scene+0x3b8 && code[i+6]==1)flag=true;
    if(!flag || count(code,size,{0xb8,1,0,0,0})!=1)return false;
    result=Layout{};
    result.scene=scene;result.in_flight=scene+0x3b8;result.rate=scene+0x2a8;result.task_scene=scene+0x2b0;
    result.task_frame=scene+0x2b8;result.task_one=scene+0x2c0;result.task_slot=scene+0x2c8;result.task=scene+0x1f0;
    return true;
}

inline bool drain_ok(const uint8_t* code,size_t size) {
    static const uint8_t loop[]={0x8b,0x43,0x3c,0x33,0xd2,0x03,0xc7,0xf7,0x73,0x38,0x48,0x8b,0x43,0x30,0x48,0x8b,0x0c,0xd0,
                                 0x48,0x8b,0xd3,0x48,0x8b,0x01,0xff,0x50,0x08,0xff,0xc7,0x3b,0x7b,0x40};
    static const uint8_t setup[]={0x48,0x8b,0xd9,0x39,0x79,0x40};
    static const uint8_t clear[]={0x48,0x8d,0x4b,0x30,0xe8};
    if(size<0x60)return false;
    size_t a=0,b=0,c=0,at_c=0;
    for(size_t i=0;i+sizeof loop<=0x60;++i)if(!std::memcmp(code+i,loop,sizeof loop))++a;
    for(size_t i=0;i+sizeof setup<=0x20;++i)if(!std::memcmp(code+i,setup,sizeof setup))++b;
    for(size_t i=0;i+sizeof clear<=0x60;++i)if(!std::memcmp(code+i,clear,sizeof clear))++c,at_c=i;
    return a==1 && b==1 && c==1 && at_c>0x30;
}

// 1.15.28's code right after the submit's return: the async test, then (async off) the wait on the task, which names the
// in-flight flag and the task again: "cmp byte [r12 + 0xa68], 0; jne; mov rbx, [r12]; cmp byte [rbx + IN_FLIGHT], 0;
// je; lea rcx, [rbx + TASK]" (31 bytes). A cross-check of decode_r12's two offsets nothing else in the block ties down.
inline bool post_block_ok(const uint8_t* after,size_t size,const Layout& l) {
    static const uint8_t a[]={0x41,0x80,0xbc,0x24,0x68,0x0a,0,0,0,0x75}, b[]={0x49,0x8b,0x1c,0x24,0x80,0xbb}, c[]={0x48,0x8d,0x8b};
    return size>=31 && !std::memcmp(after,a,sizeof a) && !std::memcmp(after+11,b,sizeof b) && u32(after+17)==l.in_flight &&
           after[21]==0 && after[22]==0x74 && !std::memcmp(after+24,c,sizeof c) && u32(after+27)==l.task;
}

inline bool decode_r12(const uint8_t* code,size_t size,uintptr_t base,uintptr_t submit,uintptr_t pre_step,Layout& result) {
    if(size<160 || size>2048)return false;
    static const uint8_t head[]={0x84,0xc0,0x0f,0x84};
    static const uint8_t tick[]={0x41,0x8b,0x85,0x3c,0x03,0,0, 0x0f,0x57,0xc9, 0xf2,0x48,0x0f,0x2a,0xc8, 0x49,0x8b,0x0c,0x24,0xe8};
    static const uint8_t scene_add[]={0x49,0x8b,0x0c,0x24,0x48,0x81,0xc1};
    if(std::memcmp(code,head,4) || std::memcmp(code+8,tick,sizeof tick) || std::memcmp(code+0x20,scene_add,sizeof scene_add) ||
       code[0x2b]!=0xe8)return false;
    auto target=[&](size_t at){int32_t r;std::memcpy(&r,code+at+1,4);return base+at+5+static_cast<intptr_t>(r);};
    if(!pre_step || target(0x1b)!=pre_step)return false;
    Layout l;
    l.scene=u32(code+0x27);
    if(l.scene<0x100 || l.scene>0x100000 || (l.scene&7))return false;
    l.drain=target(0x2b);
    l.double_tick=true;
    // the rate pick, as the original's through r12 / rdi
    if(!field(code,size,{0xf3,0x0f,0x10,0x87},0x90) ||
       !field(code,size,{0x41,0x83,0x84,0x24},0xca4) ||
       !field(code,size,{0x41,0x8b,0x9c,0x24},0xc98) ||
       !field(code,size,{0x41,0x8b,0xb4,0x24},0xc94))return false;
    if(count(code,size,{0x45,0x8b,0x94,0x24,0x90,0x0c,0,0})!=2 ||
       count(code,size,{0x4d,0x8b,0x9c,0x24,0x88,0x0c,0,0})!=2 ||
       count(code,size,{0xf3,0x41,0x0f,0x10,0x84,0x24,0xa0,0x0c,0,0})!=2 ||
       count(code,size,{0x41,0xc7,0x84,0x24,0xa4,0x0c,0,0,0x84,0x03,0,0})!=1)return false;
    // the descriptor, backwards from the submit call at the end
    static constexpr size_t kTail=74;
    const uint8_t* t=code+size-kTail;
    if(code[size-5]!=0xe8 || target(size-5)!=submit)return false;
    static const uint8_t f0[]={0x49,0x8b,0x14,0x24,0xc6,0x82}, f1[]={0xf3,0x0f,0x11,0x82}, f2[]={0x48,0x8d,0x82},
        f3[]={0x48,0x89,0x82}, f4[]={0x48,0x8b,0x45,0xf0,0x48,0x89,0x82}, f5[]={0xb8,1,0,0,0,0x89,0x82},
        f6[]={0x48,0x8d,0x8a}, f7[]={0x48,0x81,0xc2};
    if(std::memcmp(t,f0,6) || t[10]!=1 || std::memcmp(t+11,f1,4) || std::memcmp(t+19,f2,3) || std::memcmp(t+26,f3,3) ||
       std::memcmp(t+33,f4,7) || std::memcmp(t+44,f5,7) || std::memcmp(t+55,f6,3) || std::memcmp(t+62,f7,3))return false;
    l.in_flight=u32(t+6);l.rate=u32(t+15);
    if(u32(t+22)!=l.scene)return false;
    l.task_scene=u32(t+29);l.task_frame=u32(t+40);l.task_one=u32(t+51);l.task_slot=u32(t+58);l.task=u32(t+65);
    if(!descriptor_sane(l) || count(code,size,{0xb8,1,0,0,0})!=1)return false;
    // each descriptor write once in the block
    if(!field(code,size,{0xc6,0x82},l.in_flight) || !field(code,size,{0xf3,0x0f,0x11,0x82},l.rate) ||
       !field(code,size,{0x48,0x89,0x82},l.task_scene) || !field(code,size,{0x48,0x89,0x82},l.task_frame) ||
       !field(code,size,{0x89,0x82},l.task_one) || !field(code,size,{0x48,0x8d,0x8a},l.task_slot) ||
       !field(code,size,{0x48,0x81,0xc2},l.task))return false;
    result=l;return true;
}
}

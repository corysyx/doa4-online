// rb_loop_prof.cpp - 0.3.150: timing hooks on the direct callees of sub_824F4878 that nothing else hooks
// (rb_loop_prof.h). Each runs the original unchanged; the six hooked elsewhere open the same timer in their own hooks.
#include <rex/hook.h>
#include <rex/ppc/context.h>

#include "generated/default/dead_or_alive_4_init.h"
#include "rb_loop_prof.h"


REX_HOOK_RAW(sub_82308A10) {
  doa4::rb::LoopCallTimer t(0x82308A10u, ctx.lr);
  __imp__sub_82308A10(ctx, base);
}

REX_HOOK_RAW(sub_8231D248) {
  doa4::rb::LoopCallTimer t(0x8231D248u, ctx.lr);
  __imp__sub_8231D248(ctx, base);
}

REX_HOOK_RAW(sub_8231D750) {
  doa4::rb::LoopCallTimer t(0x8231D750u, ctx.lr);
  __imp__sub_8231D750(ctx, base);
}

REX_HOOK_RAW(sub_8231DCD8) {
  doa4::rb::LoopCallTimer t(0x8231DCD8u, ctx.lr);
  __imp__sub_8231DCD8(ctx, base);
}

REX_HOOK_RAW(sub_82354678) {
  doa4::rb::LoopCallTimer t(0x82354678u, ctx.lr);
  __imp__sub_82354678(ctx, base);
}

REX_HOOK_RAW(sub_82354DB0) {
  doa4::rb::LoopCallTimer t(0x82354DB0u, ctx.lr);
  __imp__sub_82354DB0(ctx, base);
}

REX_HOOK_RAW(sub_82354EB8) {
  doa4::rb::LoopCallTimer t(0x82354EB8u, ctx.lr);
  __imp__sub_82354EB8(ctx, base);
}

REX_HOOK_RAW(sub_82354F30) {
  doa4::rb::LoopCallTimer t(0x82354F30u, ctx.lr);
  __imp__sub_82354F30(ctx, base);
}

REX_HOOK_RAW(sub_82355B68) {
  doa4::rb::LoopCallTimer t(0x82355B68u, ctx.lr);
  __imp__sub_82355B68(ctx, base);
}

REX_HOOK_RAW(sub_823886D8) {
  doa4::rb::LoopCallTimer t(0x823886D8u, ctx.lr);
  __imp__sub_823886D8(ctx, base);
}

REX_HOOK_RAW(sub_823B43D0) {
  doa4::rb::LoopCallTimer t(0x823B43D0u, ctx.lr);
  __imp__sub_823B43D0(ctx, base);
}

REX_HOOK_RAW(sub_823B4BB8) {
  doa4::rb::LoopCallTimer t(0x823B4BB8u, ctx.lr);
  __imp__sub_823B4BB8(ctx, base);
}

REX_HOOK_RAW(sub_823EACB8) {
  doa4::rb::LoopCallTimer t(0x823EACB8u, ctx.lr);
  __imp__sub_823EACB8(ctx, base);
}

REX_HOOK_RAW(sub_823F8A10) {
  doa4::rb::LoopCallTimer t(0x823F8A10u, ctx.lr);
  __imp__sub_823F8A10(ctx, base);
}

REX_HOOK_RAW(sub_823FBE18) {
  doa4::rb::LoopCallTimer t(0x823FBE18u, ctx.lr);
  __imp__sub_823FBE18(ctx, base);
}

REX_HOOK_RAW(sub_82401CD8) {
  doa4::rb::LoopCallTimer t(0x82401CD8u, ctx.lr);
  __imp__sub_82401CD8(ctx, base);
}

REX_HOOK_RAW(sub_8242A5D8) {
  doa4::rb::LoopCallTimer t(0x8242A5D8u, ctx.lr);
  __imp__sub_8242A5D8(ctx, base);
}

REX_HOOK_RAW(sub_8242B778) {
  doa4::rb::LoopCallTimer t(0x8242B778u, ctx.lr);
  __imp__sub_8242B778(ctx, base);
}

REX_HOOK_RAW(sub_82449EA8) {
  doa4::rb::LoopCallTimer t(0x82449EA8u, ctx.lr);
  __imp__sub_82449EA8(ctx, base);
}

REX_HOOK_RAW(sub_8244B690) {
  doa4::rb::LoopCallTimer t(0x8244B690u, ctx.lr);
  __imp__sub_8244B690(ctx, base);
}

REX_HOOK_RAW(sub_824519A0) {
  doa4::rb::LoopCallTimer t(0x824519A0u, ctx.lr);
  __imp__sub_824519A0(ctx, base);
}

REX_HOOK_RAW(sub_82451F20) {
  doa4::rb::LoopCallTimer t(0x82451F20u, ctx.lr);
  __imp__sub_82451F20(ctx, base);
}

REX_HOOK_RAW(sub_824524A8) {
  doa4::rb::LoopCallTimer t(0x824524A8u, ctx.lr);
  __imp__sub_824524A8(ctx, base);
}

REX_HOOK_RAW(sub_82453430) {
  doa4::rb::LoopCallTimer t(0x82453430u, ctx.lr);
  __imp__sub_82453430(ctx, base);
}

REX_HOOK_RAW(sub_8245D718) {
  doa4::rb::LoopCallTimer t(0x8245D718u, ctx.lr);
  __imp__sub_8245D718(ctx, base);
}

REX_HOOK_RAW(sub_8245E580) {
  doa4::rb::LoopCallTimer t(0x8245E580u, ctx.lr);
  __imp__sub_8245E580(ctx, base);
}

REX_HOOK_RAW(sub_82472ED8) {
  doa4::rb::LoopCallTimer t(0x82472ED8u, ctx.lr);
  __imp__sub_82472ED8(ctx, base);
}

REX_HOOK_RAW(sub_82475648) {
  doa4::rb::LoopCallTimer t(0x82475648u, ctx.lr);
  __imp__sub_82475648(ctx, base);
}

REX_HOOK_RAW(sub_8247F388) {
  doa4::rb::LoopCallTimer t(0x8247F388u, ctx.lr);
  __imp__sub_8247F388(ctx, base);
}

REX_HOOK_RAW(sub_824B2DC8) {
  doa4::rb::LoopCallTimer t(0x824B2DC8u, ctx.lr);
  __imp__sub_824B2DC8(ctx, base);
}

REX_HOOK_RAW(sub_824B2EE0) {
  doa4::rb::LoopCallTimer t(0x824B2EE0u, ctx.lr);
  __imp__sub_824B2EE0(ctx, base);
}

REX_HOOK_RAW(sub_824B2F78) {
  doa4::rb::LoopCallTimer t(0x824B2F78u, ctx.lr);
  __imp__sub_824B2F78(ctx, base);
}

REX_HOOK_RAW(sub_824F0F00) {
  doa4::rb::LoopCallTimer t(0x824F0F00u, ctx.lr);
  __imp__sub_824F0F00(ctx, base);
}

REX_HOOK_RAW(sub_824F10D8) {
  doa4::rb::LoopCallTimer t(0x824F10D8u, ctx.lr);
  __imp__sub_824F10D8(ctx, base);
}

REX_HOOK_RAW(sub_824F31E8) {
  doa4::rb::LoopCallTimer t(0x824F31E8u, ctx.lr);
  __imp__sub_824F31E8(ctx, base);
}

REX_HOOK_RAW(sub_824F3E68) {
  doa4::rb::LoopCallTimer t(0x824F3E68u, ctx.lr);
  __imp__sub_824F3E68(ctx, base);
}

REX_HOOK_RAW(sub_824F4CE8) {
  doa4::rb::LoopCallTimer t(0x824F4CE8u, ctx.lr);
  __imp__sub_824F4CE8(ctx, base);
}

REX_HOOK_RAW(sub_825413D0) {
  doa4::rb::LoopCallTimer t(0x825413D0u, ctx.lr);
  __imp__sub_825413D0(ctx, base);
}

REX_HOOK_RAW(sub_82541538) {
  doa4::rb::LoopCallTimer t(0x82541538u, ctx.lr);
  __imp__sub_82541538(ctx, base);
}

REX_HOOK_RAW(sub_82542BF8) {
  doa4::rb::LoopCallTimer t(0x82542BF8u, ctx.lr);
  __imp__sub_82542BF8(ctx, base);
}

REX_HOOK_RAW(sub_82566430) {
  doa4::rb::LoopCallTimer t(0x82566430u, ctx.lr);
  __imp__sub_82566430(ctx, base);
}

REX_HOOK_RAW(sub_82566818) {
  doa4::rb::LoopCallTimer t(0x82566818u, ctx.lr);
  __imp__sub_82566818(ctx, base);
}

REX_HOOK_RAW(sub_82566B80) {
  doa4::rb::LoopCallTimer t(0x82566B80u, ctx.lr);
  __imp__sub_82566B80(ctx, base);
}

REX_HOOK_RAW(sub_82732890) {
  doa4::rb::LoopCallTimer t(0x82732890u, ctx.lr);
  __imp__sub_82732890(ctx, base);
}

REX_HOOK_RAW(sub_8274FDD8) {
  doa4::rb::LoopCallTimer t(0x8274FDD8u, ctx.lr);
  __imp__sub_8274FDD8(ctx, base);
}

REX_HOOK_RAW(sub_82758A48) {
  doa4::rb::LoopCallTimer t(0x82758A48u, ctx.lr);
  __imp__sub_82758A48(ctx, base);
}

REX_HOOK_RAW(sub_82758DB0) {
  doa4::rb::LoopCallTimer t(0x82758DB0u, ctx.lr);
  __imp__sub_82758DB0(ctx, base);
}

REX_HOOK_RAW(sub_827655C0) {
  doa4::rb::LoopCallTimer t(0x827655C0u, ctx.lr);
  __imp__sub_827655C0(ctx, base);
}

REX_HOOK_RAW(sub_8277A248) {
  doa4::rb::LoopCallTimer t(0x8277A248u, ctx.lr);
  __imp__sub_8277A248(ctx, base);
}

REX_HOOK_RAW(sub_8277A308) {
  doa4::rb::LoopCallTimer t(0x8277A308u, ctx.lr);
  __imp__sub_8277A308(ctx, base);
}

REX_HOOK_RAW(sub_82792388) {
  doa4::rb::LoopCallTimer t(0x82792388u, ctx.lr);
  __imp__sub_82792388(ctx, base);
}

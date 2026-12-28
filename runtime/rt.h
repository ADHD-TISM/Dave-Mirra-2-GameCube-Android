/* Runtime-internal declarations. */
#pragma once
#include <stdint.h>
#include "ppc.h"

void fatal(const char *fmt, ...);
void logf_(const char *fmt, ...);
uint64_t host_ticks_ns(void);

uint64_t tb_now(void);
uint32_t dec_read(void);
void dec_armed(void);
ppcfn ppc_lookup(uint32_t a);
ppcfn hle_lookup(uint32_t a);

void gx_fifo_reset_wpar(uint32_t v);
void gx_fifo_write(const void *p, int n);

extern int log_mmio;

uint32_t exi_read(uint32_t off, int size);
void exi_write(uint32_t off, int size, uint32_t v);
void exi_irq_update(void);
void exi_init(void);
uint32_t dsp_read(uint32_t off, int size);
void dsp_write(uint32_t off, int size, uint32_t v);
void dsp_irq_update(void);
void dsp_init(void);
extern uint8_t *ARAM;
void hw_init(void);
void hw_tick(void);
int pi_pending(void);
void pi_raise(int bit);
void pi_clear(int bit);
int dec_pending(void);
void thread_init(void);
void android_thread_started(void); void android_idle(void);   /* android/perf_android.c */
extern int log_threads;
uint32_t di_read(uint32_t off, int size);
void di_write(uint32_t off, int size, uint32_t v);
int di_irq(void);
void di_init(void);
extern const char *iso_path;
int pe_write(uint32_t off, int size, uint32_t v);
void gx_init(int threaded);
void gx_kick(void);
void pe_take(void);
extern uint64_t gx_wait_ns;
int pe_irq_token(void);
int pe_irq_finish(void);
extern uint64_t gx_prims, gx_verts, gx_dl_calls;
void dsp_tick(uint64_t now);
void gxr_draw(int op, int cnt, const uint8_t *p);
void gxr_bp(uint32_t reg, uint32_t val);
void gxr_xf_touch(uint32_t addr);   /* an XF memory word changed */
extern uint64_t gxr_draws, gxr_frames;
extern const char *shot_dir;
uint32_t si_read(uint32_t off, int size);
void si_write(uint32_t off, int size, uint32_t v);
int si_irq(void);
void si_poll(void);
void pad_script(const char *s);
extern int gxr_dirty;

typedef struct { unsigned count; const unsigned *addr; const ppcfn *ptr; unsigned dol_size; unsigned long long dol_fnv; } GameTables;
extern GameTables game;
const char *game_link(void);   /* NULL, or why the game code could not be loaded */

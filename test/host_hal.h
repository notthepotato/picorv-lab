/* host_hal.h - stand-ins for the Pico SDK when rv_core1.c is built for the
 * host test (test/host_core1_test.c). Not used by the firmware. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define count_of(a) (sizeof(a) / sizeof((a)[0]))
uint64_t time_us_64(void);
void busy_wait_us(uint32_t us);
static inline void tight_loop_contents(void) {}
static inline void __dmb(void) { __sync_synchronize(); }
static inline void __sev(void) {}

#define clk_sys 0
uint32_t clock_get_hz(int clk);

#define GPIO_IN  false
#define GPIO_OUT true
#define GPIO_FUNC_NULL 0x1f
void gpio_init(unsigned pin);
void gpio_set_dir(unsigned pin, bool out);
void gpio_put(unsigned pin, bool v);
bool gpio_get(unsigned pin);
void gpio_pull_up(unsigned pin);
void gpio_pull_down(unsigned pin);
void gpio_disable_pulls(unsigned pin);
void gpio_set_function(unsigned pin, int fn);
void gpio_xor_mask(uint32_t mask);
uint32_t get_rand_32(void);

/* RP2350 values (RP2350-E6 PMP bit order) */
#define RVCSR_PMPCFG0_R0_R_BITS 0x4u
#define RVCSR_PMPCFG0_R0_W_BITS 0x2u
#define RVCSR_PMPCFG0_R0_X_BITS 0x1u
#define RVCSR_PMPCFG0_R0_A_LSB  3u
#define SIO_FIFO_ST_VLD_BITS    0x1u
#define SIO_FIFO_ST_RDY_BITS    0x2u
#define OTP_ARCHSEL_STATUS_CORE1_BITS 0x2u

uint32_t hw_fifo_status(void);
void     hw_fifo_write(uint32_t v);
uint32_t hw_fifo_read(void);
void     hw_fifo_clear_flags(void);
void     hw_core1_hold_reset(bool hold);
void     hw_select_core1_riscv(void);
uint32_t hw_archsel_status(void);
uint32_t hw_mtime(void);
void     hw_mtime_enable(bool fullspeed);

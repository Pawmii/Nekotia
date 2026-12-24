#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Native loader-only lifetimes, before publication / after all children
// are quiesced. Exactly one real upstream NVPort base reference; the
// separate control event lock owns its actual vendor allocation.
int neko_nv_port_base_start(void);
int neko_nv_port_base_stop(void);
int neko_nv_port_base_check(void);
int neko_nv_port_base_idle(void);
int neko_nv_port_base_ref_check(void);
int neko_nv_control_events_start(void);
int neko_nv_control_events_stop(void);
int neko_nv_control_events_check(void);
int neko_nv_control_events_absent(void);
// Existing combined probe convenience entry points.
int neko_nv_port_start(void);
void neko_nv_port_stop(void);
int neko_nv_port_check(void);
uint32_t neko_nv_gsp_image_size(const void *data, uint32_t size);

// Services used by the NVPort OS interface.
void *neko_nv_alloc(uint64_t size);
void neko_nv_free(void *memory);
uint64_t neko_nv_time_ns(void);
uint64_t neko_nv_thread(void);
int neko_nv_can_sleep(void);
void *neko_nv_create_spin(void);
uint64_t neko_nv_lock_spin(void *lock);
void neko_nv_unlock_spin(void *lock);
void *neko_nv_create_mutex(void);
int neko_nv_lock_mutex(void *mutex, int wait);
void neko_nv_unlock_mutex(void *mutex);
void *neko_nv_create_sem(uint32_t count);
int neko_nv_wait_sem(void *sem, int wait);
void neko_nv_signal_sem(void *sem);

void *neko_nv_create_rwlock(void);
int neko_nv_lock_rw(void *lock, int write, int wait);
void neko_nv_unlock_rw(void *lock, int write);
void *neko_nv_create_completion(void);
void neko_nv_complete(void *q);
void neko_nv_wait_completion(void *q, int interruptible);
int neko_nv_delay_us(uint32_t us);
int neko_nv_delay_ms(uint32_t ms);
void neko_nv_schedule(void);
int neko_nv_realtime_ms(uint64_t *out);
int neko_nv_contention_check(void);
uint32_t neko_nv_cpu_count(void);
uint32_t neko_nv_cpu_number(void);
uint64_t neko_nv_cpu_frequency(void);
uint32_t neko_nv_firmware_boot(void);
int neko_nv_copy_from_user(void *dst, const void *src, uint32_t n);
int neko_nv_copy_to_user(void *dst, const void *src, uint32_t n);
int neko_nv_user_copy_check(void *user_cell);
int neko_nv_work_check(void);

#ifdef __cplusplus
}
#endif

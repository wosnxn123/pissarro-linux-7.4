/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ANDROID_WAKEUP_H
#define _LINUX_ANDROID_WAKEUP_H

struct irq_desc;

#ifdef CONFIG_ANDROID_WAKEUP_REASONS
void android_wakeup_begin(void);
void android_wakeup_idle_enter(void);
void android_wakeup_end(int error);
void android_wakeup_irq(struct irq_desc *desc);
unsigned int android_wakeup_claim(unsigned int parent);
void android_wakeup_child(unsigned int cycle, unsigned int parent, unsigned int irq);
void android_wakeup_abort(const char *cause, const char *name);
#else
static inline void android_wakeup_begin(void) {}
static inline void android_wakeup_idle_enter(void) {}
static inline void android_wakeup_end(int error) {}
static inline void android_wakeup_irq(struct irq_desc *desc) {}
static inline unsigned int android_wakeup_claim(unsigned int parent) { return 0; }
static inline void android_wakeup_child(unsigned int cycle, unsigned int parent, unsigned int irq) {}
static inline void android_wakeup_abort(const char *cause, const char *name) {}
#endif
#endif

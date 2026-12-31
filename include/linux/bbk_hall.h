/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_BBK_HALL_H
#define _LINUX_BBK_HALL_H

#include <linux/irqreturn.h>
#include <linux/types.h>

struct hall_ops {
	int (*get_data)(void *data, s16 *value);
	int (*set_enable)(void *data, int on);
};

struct hall_dev {
	char name[24];
	struct hall_ops *ops;
	void *data;
};

struct hall_queue;
int init_hall_queue_array(struct hall_queue *q);
struct hall_queue *init_hall_queue(int n);
void in_hall_queue(struct hall_queue *q, int up, int down);
int out_hall_queue_up(struct hall_queue *q, int off);
int out_hall_queue_down(struct hall_queue *q, int off);
int hall_queue_is_inited(struct hall_queue *q);
int queue_data_is_press(struct hall_queue *q);
int queue_data_is_move_press(struct hall_queue *q);
int queue_data_is_move_strong_press(struct hall_queue *q, int state, int polarity);
void queue_data_print(struct hall_queue *q);

void bbk_hall_core_init_queue(void);
void bbk_hall_core_init_move_queue(void);
int hall_clear_cali_data(void);
int bbk_hall_get_status(void);
int bbk_hall_core_read_data(s16 *up, s16 *down);
int bbk_hall_core_set_delay(int ms);
int bbk_hall_core_enable(int on);
int bbk_hall_core_register_device(struct hall_dev *dev);
void bbk_hall_core_unregister_device(struct hall_dev *dev);
int dhall_register_hall(char *name, void *ops, void *data);
int dhall_unregister_hall(char *name);
irqreturn_t dhall_irq_handler(int irq, void *dev_id);

void set_vib_all_time(int t);
void set_vib_up_down_count(int up, int all);
void cancel_vib_hrtimer(int arg);
bool vib_is_in_cali(void);
bool vib_is_move(void);
void vib_update_key(int key);
int init_hall_data_fake(const void *p);
int get_camera_state(void);
int vib_pwm_set_camera(int want);

#endif

#ifndef CONTROL_H
#define CONTROL_H

void init_event_group(void (* set_callback)(void));
void wait_bits(void);
void do_control(
    bool (* condition)(void),
    void (* clear_callback)(void),
    void (* set_callback)(void)
);

bool bits_is_set(void);

void control_button_fsm(
    bool (*condition)(void),
    void (*single_click_cb)(void),
    void (*double_click_cb)(void),
    void (*hold_cb)(void)
);

void control_set_online(bool online);

#endif
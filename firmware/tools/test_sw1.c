#include <assert.h>
#include "../main/sw1.h"
#include "../main/todo_screen.h"

int main(void)
{
    sw1_state_t button = {0};
    assert(task_action(799999)==TASK_TAP);
    assert(task_action(800000)==TASK_HOLD);
    assert(task_action(1599999)==TASK_HOLD);
    assert(task_action(1600000)==TASK_CANCEL);
    assert(task_action(SW1_SETUP_US)==TASK_SETUP);
    assert(task_action(SW1_STATUS_US)==TASK_STATUS);
    assert(first_open(6,3)==2);
    assert(first_open(6,63)==0);
    // Five-second hold, display refresh, release, then a separate tap.
    assert(sw1_poll(&button, true, 1000000) == SW1_NONE);
    assert(sw1_poll(&button, true, 5999999) == SW1_NONE);
    assert(sw1_poll(&button, true, 6000000) == SW1_STATUS);
    assert(sw1_poll(&button, true, 15000000) == SW1_NONE);
    assert(sw1_poll(&button, false, 15100000) == SW1_NONE);
    assert(sw1_poll(&button, false, 15130000) == SW1_NONE);
    assert(sw1_poll(&button, true, 16000000) == SW1_NONE);
    assert(sw1_poll(&button, false, 16100000) == SW1_NONE);
    assert(sw1_poll(&button, false, 16130000) == SW1_TAP);
    assert(sw1_poll(&button, false, 16200000) == SW1_NONE);

    // Ignore contact bounce and the setup gesture.
    assert(sw1_poll(&button, true, 17000000) == SW1_NONE);
    assert(sw1_poll(&button, false, 17010000) == SW1_NONE);
    assert(sw1_poll(&button, false, 17040000) == SW1_NONE);
    assert(sw1_poll(&button, true, 18000000) == SW1_NONE);
    assert(sw1_poll(&button, false, 20000000) == SW1_NONE);
    assert(sw1_poll(&button, false, 20030000) == SW1_NONE);
    return 0;
}

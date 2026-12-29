// Controller port: a digital pad in the first slot. Memory cards go through the
// system calls instead.
#include "psx.h"

u16 pad_buttons = 0xFFFF;
static u32 control, mode, baud;
static u32 status = 5;
static u8 received = 0xFF;
static int has_received;
static int step;
static int acknowledge;

static u8 exchange(u8 out)
{
    u8 in = 0xFF;

    acknowledge = 0;
    if (control & 0x2000) // the second slot is empty
        return 0xFF;
    switch (step) {
    case 0:
        if (out != 0x01) {
            step = -1;
            return 0xFF;
        }
        break;
    case 1:
        if (out != 0x42) {
            step = -1;
            return 0xFF;
        }
        in = 0x41;
        break;
    case 2: in = 0x5A; break;
    case 3: in = (u8)pad_buttons; break;
    case 4: in = (u8)(pad_buttons >> 8); break;
    default: return 0xFF;
    }
    acknowledge = step < 4;
    step++;
    return in;
}

u32 sio_read(u32 address, int size)
{
    switch (address & 15) {
    case 0:
        has_received = 0;
        return received;
    case 4: return status | (has_received ? 2 : 0);
    case 8: return mode;
    case 10: return control;
    case 14: return baud;
    }
    return 0;
}

void sio_write(u32 address, u32 value)
{
    switch (address & 15) {
    case 0:
        received = exchange((u8)value);
        has_received = 1;
        if (acknowledge)
            hw_schedule(EVENT_SIO, 500);
        break;
    case 8: mode = value; break;
    case 10:
        control = value & 0xFFFF;
        if (value & 0x10)
            status &= ~0x200u;
        if (value & 0x40) {
            control = mode = 0;
            step = 0;
            hw_cancel(EVENT_SIO);
        }
        if (!(value & 2))
            step = 0;
        break;
    case 14: baud = value; break;
    }
}

void sio_event(void)
{
    if (control & 0x1000) {
        status |= 0x200;
        hw_irq(IRQ_SIO0);
    }
}

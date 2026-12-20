#include <Arduino.h>
#include <Servo.h>

#include "pico/mutex.h"
#include "hardware/timer.h"

#include "Bluewhale.h"

#include "nthaka.h"
#include "nthaka/dol.h"
#include "nthaka/nxmc2.h"
#include "nthaka/orca.h"
#include "nthaka/pokecon.h"

#include "jiangtun.h"

#ifdef JIANGTUN_CONFIG_BOARD_XIAO_RP2350

#define PIN_RESET D10
#define PIN_SERVO D6
#define PIN_GAMECUBE D5

#else // JIANGTUN_CONFIG_BOARD_PICO

#define PIN_RESET 3
#define PIN_SERVO 6
#define PIN_GAMECUBE 5

#endif

#define initLED()                       \
    do                                  \
    {                                   \
        pinMode(LED_BUILTIN, OUTPUT);   \
        digitalWrite(LED_BUILTIN, LOW); \
    } while (0)
#define turnOnLED() (digitalWrite(LED_BUILTIN, HIGH))
#define turnOffLED() (digitalWrite(LED_BUILTIN, LOW))

/*
 * core0 deserializes serial commands and pushes them into a ring queue.
 * core1 pops one command per GameCube poll and answers the poll.
 * Every queued command is written to the GameCube at least once, so
 * short presses can no longer vanish while core1 is waiting for the
 * console to poll.
 *
 * core1 picks the command *after* the console has started a poll (while
 * the rest of the poll command is still arriving), so a command that
 * reached core0 just before a poll is answered in that poll instead of
 * the following one.
 */
static mutex_t mtx;
static constexpr size_t kQueueSize = 64;
static jiangtun::Command queue_[kQueueSize];
static size_t queueHead = 0;  // next entry core1 will send
static size_t queueCount = 0; // number of queued entries

/*************************************************************************
 **                                                                     **
 **                                                   .oooo.            **
 **                                                  d8P'`Y8b           **
 **           .ooooo.   .ooooo.  oooo d8b  .ooooo.  888    888          **
 **          d88' `"Y8 d88' `88b `888""8P d88' `88b 888    888          **
 **          888       888   888  888     888ooo888 888    888          **
 **          888   .o8 888   888  888     888    .o `88b  d88'          **
 **          `Y8bod8P' `Y8bod8P' d888b    `Y8bod8P'  `Y8bd8P'           **
 **                                                                     **
 **                                                                     **
 **                                                                     **
 *************************************************************************/
// figlet -t -f roman core0

static dol_format_handler_t dol;
static nxmc2_format_handler_t nxmc2;
static orca_format_handler_t orca;
static pokecon_format_handler_t pokecon;
static nthaka_format_handler_t *fmts[] = {(nthaka_format_handler_t *)&nxmc2,
                                          (nthaka_format_handler_t *)&orca,
#ifdef JIANGTUN_CONFIG_ENABLE_DOL
                                          (nthaka_format_handler_t *)&dol
#else
                                          (nthaka_format_handler_t *)&pokecon
#endif // JIANGTUN_CONFIG_ENABLE_DOL
};
static size_t auto_reset_release_idx[] = {1,
#ifdef JIANGTUN_CONFIG_ENABLE_DOL
                                          2
#endif // JIANGTUN_CONFIG_ENABLE_DOL
};
static size_t auto_reset_release_idx_size = sizeof(auto_reset_release_idx) / sizeof(auto_reset_release_idx[0]);
static nthaka_multi_format_handler_t fmt;
static nthaka_buffer_t buf;

// core0-only parser state
static Gamecube_Report_t report_work;
static nthaka_button_state_t prev_home = NTHAKA_BUTTON_RELEASED;
static uint32_t last_byte_millis = 0;
static bool buf_pending = false;

// The LED is turned off from loop() 100 ms after the last command, instead
// of with one alarm per command: a burst of commands would otherwise fill
// the alarm pool, which is also needed to release the reset line.
static bool led_on = false;
static uint32_t led_on_millis = 0;

static inline void blinkLEDAsync()
{
    turnOnLED();
    led_on = true;
    led_on_millis = millis();
}

static jiangtun::Command makeCommand(nthaka_gamepad_state_t &gamepad, size_t idx)
{
    jiangtun::Command cmd;

    // Determine the reset action from the home button edge.
    cmd.action = jiangtun::ResetAction::Nothing;
    nthaka_button_state_t next_home = gamepad.home;
    if (prev_home != next_home)
    {
        if (next_home == NTHAKA_BUTTON_PRESSED)
        {
            cmd.action = jiangtun::ResetAction::Press;

            for (size_t i = 0; i < auto_reset_release_idx_size; i++)
            {
                if (auto_reset_release_idx[i] == idx)
                {
                    cmd.action = jiangtun::ResetAction::PressRelease;
                    // These formats never send an explicit release, so
                    // rearm the edge detector for the next press.
                    next_home = NTHAKA_BUTTON_RELEASED;
                    break;
                }
            }
        }
        else
        {
            cmd.action = jiangtun::ResetAction::Release;
        }
        prev_home = next_home;
    }

    // Convert nthaka_gamepad_state_t to Gamecube_Report_t
    report_work.y = gamepad.y == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.b = gamepad.b == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.a = gamepad.a == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.x = gamepad.x == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.l = gamepad.l == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.r = gamepad.r == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.z = gamepad.zr == NTHAKA_BUTTON_PRESSED ? 1U : 0U;
    report_work.start = gamepad.plus == NTHAKA_BUTTON_PRESSED ? 1U : 0U;

    switch (gamepad.hat)
    {
    case NTHAKA_HAT_UP:
        report_work.dup = 1U;
        report_work.dright = 0U;
        report_work.ddown = 0U;
        report_work.dleft = 0U;
        break;

    case NTHAKA_HAT_UPRIGHT:
        report_work.dup = 1U;
        report_work.dright = 1U;
        report_work.ddown = 0U;
        report_work.dleft = 0U;
        break;

    case NTHAKA_HAT_RIGHT:
        report_work.dup = 0U;
        report_work.dright = 1U;
        report_work.ddown = 0U;
        report_work.dleft = 0U;
        break;

    case NTHAKA_HAT_DOWNRIGHT:
        report_work.dup = 0U;
        report_work.dright = 1U;
        report_work.ddown = 1U;
        report_work.dleft = 0U;
        break;

    case NTHAKA_HAT_DOWN:
        report_work.dup = 0U;
        report_work.dright = 0U;
        report_work.ddown = 1U;
        report_work.dleft = 0U;
        break;

    case NTHAKA_HAT_DOWNLEFT:
        report_work.dup = 0U;
        report_work.dright = 0U;
        report_work.ddown = 1U;
        report_work.dleft = 1U;
        break;

    case NTHAKA_HAT_LEFT:
        report_work.dup = 0U;
        report_work.dright = 0U;
        report_work.ddown = 0U;
        report_work.dleft = 1U;
        break;

    case NTHAKA_HAT_UPLEFT:
        report_work.dup = 1U;
        report_work.dright = 0U;
        report_work.ddown = 0U;
        report_work.dleft = 1U;
        break;

    case NTHAKA_HAT_NEUTRAL:
    default:
        report_work.dup = 0U;
        report_work.dright = 0U;
        report_work.ddown = 0U;
        report_work.dleft = 0U;
        break;
    }

    // There are a few games that do not handle yAxis=0 and cyAxis=0 correctly.
    report_work.xAxis = gamepad.l_stick.x;
    uint8_t y_axis = 0xFF - gamepad.l_stick.y;
    report_work.yAxis = y_axis == 0U ? 1U : y_axis;

    report_work.cxAxis = gamepad.r_stick.x;
    uint8_t cy_axis = 0xFF - gamepad.r_stick.y;
    report_work.cyAxis = cy_axis == 0U ? 1U : cy_axis;

    cmd.report = report_work;
    return cmd;
}

static void pushCommand(const jiangtun::Command &cmd)
{
    mutex_enter_blocking(&mtx);
    if (queueCount < kQueueSize)
    {
        queue_[(queueHead + queueCount) % kQueueSize] = cmd;
        queueCount++;
    }
    else
    {
        // Queue overflow: fold the newest entry into the one before it
        // (OR the buttons so no press is lost, keep the newer analog
        // values), then store this command as the newest entry.
        // The last entry is therefore always the latest command itself:
        // a release that arrives during an overflow must not be merged
        // into a state that keeps the button held.
        jiangtun::Command &last = queue_[(queueHead + queueCount - 1) % kQueueSize];
        jiangtun::Command &prev = queue_[(queueHead + queueCount - 2) % kQueueSize];
        prev.report.a |= last.report.a;
        prev.report.b |= last.report.b;
        prev.report.x |= last.report.x;
        prev.report.y |= last.report.y;
        prev.report.l |= last.report.l;
        prev.report.r |= last.report.r;
        prev.report.z |= last.report.z;
        prev.report.start |= last.report.start;
        prev.report.dup |= last.report.dup;
        prev.report.ddown |= last.report.ddown;
        prev.report.dleft |= last.report.dleft;
        prev.report.dright |= last.report.dright;
        prev.report.xAxis = last.report.xAxis;
        prev.report.yAxis = last.report.yAxis;
        prev.report.cxAxis = last.report.cxAxis;
        prev.report.cyAxis = last.report.cyAxis;
        prev.report.left = last.report.left;
        prev.report.right = last.report.right;
        if (last.action != jiangtun::ResetAction::Nothing)
        {
            prev.action = last.action;
        }
        last = cmd;
    }
    mutex_exit(&mtx);
}

void setup()
{
    mutex_init(&mtx);

    Serial.begin(9600);

    initLED();

    dol_format_handler_init(&dol);
    nxmc2_format_handler_init(&nxmc2);
    orca_format_handler_init(&orca);
    pokecon_format_handler_init(&pokecon);
    nthaka_multi_format_handler_init(&fmt, fmts, 3);
    nthaka_buffer_init(&buf, (nthaka_format_handler_t *)&fmt);

    report_work = defaultGamecubeData.report;
}

void loop()
{
    static nthaka_gamepad_state_t out;

    if (led_on && (uint32_t)(millis() - led_on_millis) >= 100)
    {
        turnOffLED();
        led_on = false;
    }

    // Discard a stalled partial packet so a desynced stream can recover.
    if (buf_pending && (uint32_t)(millis() - last_byte_millis) > 100)
    {
        nthaka_buffer_clear(&buf);
        buf_pending = false;
    }

    while (Serial.available() > 0)
    {
        int c = Serial.read();
        if (c < 0)
        {
            break;
        }
        last_byte_millis = millis();

        nthaka_buffer_state_t s = nthaka_buffer_append(&buf, (uint8_t)c, &out);
        if (s == NTHAKA_BUFFER_REJECTED)
        {
            // The rejected byte may be the first byte of the next command
            // (a truncated packet followed by a new one), so try it once
            // more against an empty buffer instead of dropping it.
            nthaka_buffer_clear(&buf);
            s = nthaka_buffer_append(&buf, (uint8_t)c, &out);
            if (s == NTHAKA_BUFFER_REJECTED)
            {
                nthaka_buffer_clear(&buf);
                buf_pending = false;
                continue;
            }
        }
        if (s == NTHAKA_BUFFER_PENDING)
        {
            buf_pending = true;
            continue;
        }

        // NTHAKA_BUFFER_ACCEPTED
        size_t *idx_ = nthaka_multi_format_handler_get_last_deserialized_index(&fmt);
        size_t idx = idx_ != nullptr ? *idx_ : 0;

        pushCommand(makeCommand(out, idx));
        blinkLEDAsync();

        nthaka_buffer_clear(&buf);
        buf_pending = false;
    }
}

/*************************************************************************
 **                                                                     **
 **                                                   .o                **
 **                                                 o888                **
 **           .ooooo.   .ooooo.  oooo d8b  .ooooo.   888                **
 **          d88' `"Y8 d88' `88b `888""8P d88' `88b  888                **
 **          888       888   888  888     888ooo888  888                **
 **          888   .o8 888   888  888     888    .o  888                **
 **          `Y8bod8P' `Y8bod8P' d888b    `Y8bod8P' o888o               **
 **                                                                     **
 **                                                                     **
 **                                                                     **
 *************************************************************************/
// figlet -t -f roman core1

static CGamecubeConsole gamecube(PIN_GAMECUBE);

static Servo servo;

// core1-only. Holds status/origin and the last sent report; rumble state
// written back by gamecube.write() is preserved across polls.
static Gamecube_Data_t gc_data = defaultGamecubeData;

static void initGamecube(CGamecubeConsole &console, Gamecube_Data_t &data)
{
    data.report.a = 0;
    data.report.b = 0;
    data.report.x = 0;
    data.report.y = 0;
    data.report.start = 0;
    data.report.dleft = 0;
    data.report.dright = 0;
    data.report.ddown = 0;
    data.report.dup = 0;
    data.report.z = 0;
    data.report.r = 0;
    data.report.l = 0;
    data.report.xAxis = 128;
    data.report.yAxis = 128;
    data.report.cxAxis = 128;
    data.report.cyAxis = 128;
    data.report.left = 0;
    data.report.right = 0;

    // Magic spell to make the controller be recognized by the Gamecube
    data.report.start = 1;
    console.write(data);
    data.report.start = 0;
    console.write(data);
}

static inline void pressReset()
{
    servo.write(65);
    pinMode(PIN_RESET, OUTPUT);
    digitalWrite(PIN_RESET, LOW);
}

static inline int64_t releaseReset(alarm_id_t _0, void *_1)
{
    servo.write(90);
    pinMode(PIN_RESET, INPUT);
    return 0;
}

void setup1()
{
    // Wait `mutex_init(&mtx);`
    delay(10);

    initGamecube(gamecube, gc_data);

    servo.attach(PIN_SERVO, 500, 2400);
    pinMode(PIN_RESET, INPUT);
    releaseReset(0, nullptr);
}

// Not declared in Bluewhale's headers.
extern "C" void gc_report_convert(Gamecube_Report_t *report, Gamecube_Report_t *dest_report, uint8_t mode);

// Answers one command from the console. Same protocol handling and same
// response timing as Bluewhale's gc_write(), with one difference: gc_write()
// is given the report before it starts waiting for the console, so a command
// that arrives while it waits misses that poll. Here the head of the queue is
// peeked after the first byte of a poll (0x40) has arrived, while its other
// two bytes are still on the wire (about 64 us), and that command is answered
// in this very poll.
// Returns 0 = no input/error, 1 = init, 2 = origin, 3..5 = read.
static uint8_t __no_inline_not_in_flash_func(answerCommand)(jiangtun::Command &cmd, bool &has_cmd)
{
    uint8_t ret = 0;

    // After receiving the command there are at most 80us to respond.
    uint8_t command[1];
    uint8_t receivedBytes = gc_n64_get(PIN_GAMECUBE, command, 1, false);

    // Init or reset
    if (receivedBytes == 1 && (command[0] == 0x00 || command[0] == 0xFF))
    {
        busy_wait_us(3);
        gc_n64_send(PIN_GAMECUBE, gc_data.status.raw8, 3);
        ret = 1;
    }
    // Get origin or recalibrate
    else if (receivedBytes == 1 && (command[0] == 0x41 || command[0] == 0x42))
    {
        busy_wait_us(3);
        gc_n64_send(PIN_GAMECUBE, gc_data.origin.raw8, 10);
        ret = 2;
    }
    // Get data
    else if (command[0] == 0x40)
    {
        // Never wait for core0 inside the response window: if it holds the
        // lock at this instant, the command simply goes out on the next poll.
        if (!has_cmd && mutex_try_enter(&mtx, nullptr))
        {
            if (queueCount > 0)
            {
                cmd = queue_[queueHead];
                has_cmd = true;
            }
            mutex_exit(&mtx);
            if (has_cmd)
            {
                gc_data.report = cmd.report;
            }
        }

        uint8_t receivedByte2[2] = {0, 0};
        gc_n64_get(PIN_GAMECUBE, receivedByte2, 2, true);
        Gamecube_Report_t dest_report;
        gc_report_convert(&gc_data.report, &dest_report, receivedByte2[0]);
        busy_wait_us(3);
        gc_n64_send(PIN_GAMECUBE, dest_report.raw8, 8);
        ret = 3;
        if ((receivedByte2[1] % 4) == 0x01)
        {
            ret = 4;
        }
        else if ((receivedByte2[1] % 4) == 0x02)
        {
            ret = 5;
        }
    }

    if (ret == 0)
    {
        // Same recovery as gc_write(): wait for up to 3 bytes + stop bit,
        // then reset the PIO state machine.
        busy_wait_us(130);
        gc_n64_reset();
    }

    return ret;
}

// Same flow as CGamecubeConsole::write(): answer init -> origin -> read in a
// row, and keep the rumble state requested by the console.
static bool __no_inline_not_in_flash_func(answerConsole)(jiangtun::Command &cmd, bool &has_cmd)
{
    // Gamecube will refuse the controller if it was not initialized.
    if (gc_data.report.origin)
    {
        return false;
    }

    uint8_t ret = answerCommand(cmd, has_cmd);
    if (ret == 1)
    {
        ret = answerCommand(cmd, has_cmd);
    }
    if (ret == 2)
    {
        ret = answerCommand(cmd, has_cmd);
    }

    if (ret == 3 || ret == 5)
    {
        gc_data.status.rumble = false;
        return true;
    }
    if (ret == 4)
    {
        gc_data.status.rumble = true;
        return true;
    }
    return false;
}

void loop1()
{
    jiangtun::Command cmd;
    bool has_cmd = false;

    bool ok = answerConsole(cmd, has_cmd);

    // Advance the queue only after the report actually reached the console.
    // has_cmd is set only when a poll was answered with the queued command.
    if (!ok || !has_cmd)
    {
        return;
    }

    mutex_enter_blocking(&mtx);
    queueHead = (queueHead + 1) % kQueueSize;
    queueCount--;
    mutex_exit(&mtx);

    switch (cmd.action)
    {
    case jiangtun::ResetAction::Press:
        pressReset();
        break;

    case jiangtun::ResetAction::Release:
        releaseReset(0, nullptr);
        break;

    case jiangtun::ResetAction::PressRelease:
        pressReset();
        add_alarm_in_ms(500, releaseReset, nullptr, false);
        break;

    case jiangtun::ResetAction::Nothing:
    default:
        break;
    }
}

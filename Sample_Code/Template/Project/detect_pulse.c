/*_____ I N C L U D E S ____________________________________________________*/
#include <stdio.h>

#include "numicro_8051.h"

#include "detect_pulse.h"

/*_____ D E C L A R A T I O N S ____________________________________________*/

/*_____ D E F I N I T I O N S ______________________________________________*/
volatile OUTPUT_PULSE_MANAGER_T g_OutputPulseManager = 
{
    100U,   /* duty_resolution */
    50U,    /* duty_percent default 50% */
    50U,    /* duty_latched  */
    0U,     /* mode0         */
    0U      /* mode100       */
};

volatile DETECT_PULSE_MANAGER_T g_DetectPulseManager = 
{
    DETECT_STATE_HIGH,/* state */
    0UL,              /* sum_low */
    0U,               /* tick100us */
    0U,               /* low_start_tick */
    0U,               /* duty_start_tick */
    0U,               /* pending_start_tick */
    0U,               /* high_ticks */
    0U,               /* last_low_ticks */
    0U,               /* fixed_low_ticks */
    0xFFFFU,          /* min_low */
    0U,               /* max_low */
    0U,               /* sample_cnt */
    0U,               /* calib_done */
    1U,               /* prev_input_state (assume idle HIGH) */

    0U,               /*low_fast_started*/
    0U,               /*low_fast_tick*/

};
#define SYS_CLOCK_HZ 				(24000000ul)

#define PWM_DIV_FOR_CARRIER         (128UL)
#define PWM_CLK_HZ                  (SYS_CLOCK_HZ / PWM_DIV_FOR_CARRIER)

#define DUTY_MAX_PERCENT            (100U)

/*_____ M A C R O S ________________________________________________________*/

/*_____ F U N C T I O N S __________________________________________________*/

static void PWM5_ForceGpioLow(void)
{
    /* Disable PWM pin mapping, then drive pin low as GPIO */
    DISABLE_PWM0_CH5_P15_OUTPUT;
    P15_PUSHPULL_MODE;
    P15 = 0;
}

static void PWM5_EnablePwmMapping(void)
{
    /* Enable PWM pin mapping */
    P15_PUSHPULL_MODE;
    ENABLE_PWM0_CH5_P15_OUTPUT;
}

static void PWM0_AlignCounterToZero(void)
{
    /* Purpose: align PWM counter phase to a known start.
       Risk if not done: first pulse width becomes random when output mapping is enabled mid-cycle. */

    /* Stop PWM global run (if macro exists in BSP) */
    clr_PWMCON0_PWMRUN;

    /* Reload period/compare from shadow regs */
    set_PWMCON0_LOAD;

    set_PWMCON0_CLRPWM;

    /* Run PWM */
    set_PWMCON0_PWMRUN;
}

static void PWM0_SetPeriodByLowTicks(unsigned int low_ticks)
{
    unsigned long freq_hz;
    unsigned long period_ticks_ul;
    unsigned int period_ticks;

    if (low_ticks == 0U)
    {
        return;
    }

    /* carrier = 1 / LOW_period -> 10000 / low_ticks (Hz), tick = 100us */
    freq_hz = 10000UL / (unsigned long)low_ticks;
    if (freq_hz == 0UL)
    {
        freq_hz = 1UL;
    }

    /* period_ticks = PWM_CLK_HZ / freq_hz (rounded) */
    period_ticks_ul = (PWM_CLK_HZ + (freq_hz / 2UL)) / freq_hz;

    if (period_ticks_ul < 2UL)
    {
        period_ticks_ul = 2UL;
    }
    if (period_ticks_ul > 65535UL)
    {
        period_ticks_ul = 65535UL;
    }

    period_ticks = (unsigned int)period_ticks_ul;

    PWMPH = HIBYTE(period_ticks - 1U);
    PWMPL = LOBYTE(period_ticks - 1U);
    set_PWMCON0_LOAD;
}

void PWM0_BaseInit(void)
{
    unsigned int period_ticks;

    /* base clock/mode */
    PWM0_IMDEPENDENT_MODE;
    PWM0_CLOCK_DIV_128;

    /* default: assume 100Hz input -> LOW=5ms -> carrier=200Hz
     * carrier=200Hz -> period_ticks = 187500/200 = 937.5 -> 938
     */
    period_ticks = (unsigned int)((PWM_CLK_HZ + 100UL) / 200UL);

    PWMPH = HIBYTE(period_ticks - 1U);
    PWMPL = LOBYTE(period_ticks - 1U);

    set_PWMCON0_LOAD;
    set_PWMCON0_PWMRUN; /* keep running globally */
}


static void PWM5_SetDuty_UpdateOnly(unsigned int duty_percent)
{
    unsigned int period_ticks;
    unsigned int cmp;
    unsigned long tmp;

    if (duty_percent > DUTY_MAX_PERCENT)
    {
        duty_percent = DUTY_MAX_PERCENT;
    }

    period_ticks = (unsigned int)(MAKEWORD(PWMPH, PWMPL) + 1U);

    tmp = ((unsigned long)duty_percent * (unsigned long)period_ticks) + 50UL;
    cmp = (unsigned int)(tmp / 100UL);

    ENABLE_SFR_PAGE1;
    PWM5H = HIBYTE(cmp);
    PWM5L = LOBYTE(cmp);
    ENABLE_SFR_PAGE0;

    set_PWMCON0_LOAD;
}

/* local helper */
static unsigned int elapsed_ticks(unsigned int now, unsigned int start)
{
    unsigned int dt;

    dt = (unsigned int)(now - start);
    return dt;
}

void Reset_EINT_calibration(void)
{
    EA = 0;

    g_DetectPulseManager.sum_low            = 0UL;
    g_DetectPulseManager.low_start_tick     = 0U;
    g_DetectPulseManager.duty_start_tick    = 0U;
    g_DetectPulseManager.pending_start_tick = 0U;
    g_DetectPulseManager.high_ticks         = 0U;
    g_DetectPulseManager.last_low_ticks     = 0U;
    g_DetectPulseManager.fixed_low_ticks    = 0U;

    g_DetectPulseManager.min_low            = 0xFFFFU;
    g_DetectPulseManager.max_low            = 0U;
    g_DetectPulseManager.sample_cnt         = 0U;
    g_DetectPulseManager.calib_done         = 0U;
    g_DetectPulseManager.state              = DETECT_STATE_HIGH;

    EA = 1;
}

/* duty setter: clamp 0..100, atomic vs ISR */
void PWM_SetDutyPercent(unsigned int duty_percent_input)
{
    unsigned int d;

    if (duty_percent_input > g_OutputPulseManager.duty_resolution)
    {
        d = g_OutputPulseManager.duty_resolution;
    }
    else
    {
        d = duty_percent_input;
    }

    EA = 0;
    g_OutputPulseManager.duty_percent = d;
    EA = 1;
}

// Put under timer : 100us irq
void output_pulse_irq(void)
{
    unsigned int now;
    unsigned int dt_low;
    unsigned char curr_input_state;
    unsigned int dt;

    g_DetectPulseManager.tick100us++;

    curr_input_state = (P17 == 1) ? 1U : 0U;
    now  = g_DetectPulseManager.tick100us;

#ifdef ENABLE_NOISE_FILTER
    /* If we started PWM immediately, validate LOW stays LOW for LOW_CONFIRM_TICKS */
    if (g_DetectPulseManager.low_fast_started != 0U)
    {
        dt = (unsigned int)(now - g_DetectPulseManager.low_fast_tick);

        if (curr_input_state != 0U)
        {
            /* Bounced back to HIGH -> treat as noise, rollback */
            PWM5_ForceGpioLow();
            g_DetectPulseManager.low_fast_started = 0U;
            g_DetectPulseManager.state = DETECT_STATE_HIGH;
        }
        else
        {
            /* Still LOW */
            if (dt >= LOW_CONFIRM_TICKS)
            {
                /* Confirmed, keep running */
                g_DetectPulseManager.low_fast_started = 0U;
            }
        }
    }
#endif

    /* 2) handle LOW_ACTIVE window (carrier enable + end-of-window) */
    if (g_DetectPulseManager.state == DETECT_STATE_LOW_ACTIVE)
    {
        if (curr_input_state == 0U)
        {
            /* keep PWM running during LOW window */
            dt = dt;
        }
        else
        {
            /* LOW window ended (rising edge) */
            PWM5_ForceGpioLow();

            g_OutputPulseManager.mode0   = 0U;
            g_OutputPulseManager.mode100 = 0U;

            dt_low = (unsigned int)(now - g_DetectPulseManager.low_start_tick);

            if (dt_low >= MIN_LOW_TICKS)
            {
                /* accept as valid LOW window for statistics */
                g_DetectPulseManager.last_low_ticks = dt_low;

                if ((dt_low >= PERIOD_MIN_TICKS) && (dt_low <= PERIOD_MAX_TICKS))
                {
                    if (g_DetectPulseManager.sample_cnt == 0U)
                    {
                        g_DetectPulseManager.min_low = dt_low;
                        g_DetectPulseManager.max_low = dt_low;
                    }

                    g_DetectPulseManager.sum_low += (unsigned long)dt_low;

                    if (dt_low < g_DetectPulseManager.min_low)
                    {
                        g_DetectPulseManager.min_low = dt_low;
                    }
                    if (dt_low > g_DetectPulseManager.max_low)
                    {
                        g_DetectPulseManager.max_low = dt_low;
                    }

                    g_DetectPulseManager.sample_cnt++;
                    if (g_DetectPulseManager.sample_cnt >= DETECT_PULSE_SAMPLES)
                    {
                        g_DetectPulseManager.sum_low -=
                            (unsigned long)g_DetectPulseManager.min_low;
                        g_DetectPulseManager.sum_low -=
                            (unsigned long)g_DetectPulseManager.max_low;

                        g_DetectPulseManager.fixed_low_ticks =
                            (unsigned int)(g_DetectPulseManager.sum_low /
                                           (unsigned long)(DETECT_PULSE_SAMPLES - 2U));

                        g_DetectPulseManager.calib_done = 1U;

                        g_DetectPulseManager.sum_low    = 0UL;
                        g_DetectPulseManager.sample_cnt = 0U;
                        g_DetectPulseManager.min_low    = 0xFFFFU;
                        g_DetectPulseManager.max_low    = 0U;
                    }
                }
            }

            g_DetectPulseManager.state = DETECT_STATE_HIGH;
        }
    }

    /* Hard gate: when input is HIGH, force output LOW */
    if ((g_DetectPulseManager.prev_input_state == 0U) && (curr_input_state != 0U))
    {
        /* Disable PWM pin mapping, then drive pin low as GPIO */
        PWM5_ForceGpioLow();
    }
    g_DetectPulseManager.prev_input_state = curr_input_state;
}

void input_pulse_irq(void)
{
    unsigned int now;
    unsigned int dt_low;

    now = g_DetectPulseManager.tick100us;

    /* only start pending when not already inside a LOW window */
    if ((g_DetectPulseManager.state == DETECT_STATE_HIGH) && (P17 == 0))
    {
        /* Decide dt_low using last known value (no waiting) */
        if (g_DetectPulseManager.calib_done != 0U)
        {
            dt_low = g_DetectPulseManager.fixed_low_ticks;
        }
        else if (g_DetectPulseManager.last_low_ticks != 0U)
        {
            dt_low = g_DetectPulseManager.last_low_ticks;
        }
        else
        {
            dt_low = 50U;
        }

        /* Start immediately (no 100us scheduling delay) */
        g_DetectPulseManager.low_start_tick   = now;
        g_DetectPulseManager.low_fast_tick    = now;
        g_DetectPulseManager.low_fast_started = 1U;
        g_DetectPulseManager.state            = DETECT_STATE_LOW_ACTIVE;

        PWM5_ForceGpioLow();
        PWM0_SetPeriodByLowTicks(dt_low);
        PWM5_SetDuty_UpdateOnly((unsigned int)g_OutputPulseManager.duty_percent);
        PWM0_AlignCounterToZero();
        PWM5_EnablePwmMapping();
    }
}

void INT1_ISR(void) interrupt 2          // Vector @  0x03
{
    _push_(SFRS);	
	
    input_pulse_irq();

    clr_TCON_IE1;          //clr int flag wait next falling edge

    _pop_(SFRS);
}

void EINT1_Init(void)
{
    /* INT1 pin P1.7 as Quasi mode with internal pull-high */
    P17_QUASI_MODE;
    P17 = 1;
    INT1_FALLING_EDGE_TRIG;             //setting trig condition level or edge
    set_IE_EX1;                         //INT1_Enable;
    ENABLE_GLOBAL_INTERRUPT;            //Global interrupt enable

    /* init PWM0 base + keep P1.5 LOW */
    PWM0_BaseInit();
    /* Keep mapping always ON to avoid pin mux glitch */
    P15_PUSHPULL_MODE;
    ENABLE_PWM0_CH5_P15_OUTPUT;

    /* Default force LOW */
    PWM5_SetDuty_UpdateOnly(0U);

    g_DetectPulseManager.prev_input_state = (P17 == 0) ? 0U : 1U;
    g_DetectPulseManager.state            = DETECT_STATE_HIGH;
}

/* debug helper:
 * print LOW window ticks and an approximate frequency
 * (assuming LOW window = half period and tick≈100us)
 */
void Detect_GetFreq_log(void)
{
    unsigned int Tlow;
    unsigned int approx_freq;

    Tlow = g_DetectPulseManager.fixed_low_ticks;
    
    if (Tlow == 0U)
    {
        printf("Detect: not ready yet\r\n");
    }
    else
    {
        /* approximate: freq ≈ 10000 / (2 * Tlow)
           - 10000 comes from: 1 / (Tlow * 2 * 100us) = 10000 / (2*Tlow)
           - this assumes LOW ≈ half period and 1 tick ≈ 100us */
        approx_freq = (unsigned int)(10000U / (2U * Tlow));
        printf("Detect: Tlow=%u ticks, approx freq=%u Hz (assume 50%% duty, 100us tick)\r\n",
               Tlow,
               approx_freq);    
    }

}

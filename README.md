# MS51_INT_PWM_III
MS51_INT_PWM_III

update @ 2025/12/23

1. base on 

https://github.com/released/MS51_INT_PWM , 
https://github.com/released/MS51_INT_PWMII , 

add filter noise flow , 

when trig state : DETECT_STATE_LOW_PENDING under input_pulse_irq in EINT irq

base on output_pulse_irq in 100us timer irq , will FILTER noise base on LOW_CONFIRM_TICKS , 

2. below is function setting , 

P1.7 : EINT

P1.5 : PWM (period change depend on P1.7 low period)

P1.0 : GPIO + timer , to emulate external input pulse , connect to P1.7


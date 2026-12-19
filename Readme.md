This project allows to log about 30 data from TSDZ8 controller at a quite high speed (e.g. 49Hz).
The data can then be converted to a csv file and/or analysed with a provided html program.

It uses a cheap RP2040 zero board and a level converter board. This board contains at least 2Mb flash. Part of it is used to store the firmware but about 1.5 Mb is free to record the TSDZ8 data. 

Total cost of this project is about 10€.


# 1. Hardware.

You need :
- a board like the rp2040 zero. 
- a board like a CJMCU 0108 (level shifter) because Rp2040 need 3.3V and not 5V tolerant while controller uses 5V signals.
- a wheel speed extension cable and a 4 pins connectors (male + female).

Cut the wheel speed extension cable. Reconnect all wires but add also a female connector on SWDIO, SWCLK, GND and 5V Vcc.

Then connect
- male connector 5V to RP2040 5V and to CJMCU VB
- male connector Gnd to RP2040 Gnd and to CJMCU Gnd
- male connector SWCLK to CJMCU B3 (=SWCLK high level)
- male connector SWDIO to CJMCU B5 (=SWDIO high level)
- RP2040 3.3 to CJMCU VA and to CJMCU OE
- RP2040 gpio 2 to CJMCU A3 (=SWCLK low level)
- RP2040 gpio 3 to CJMCU A5 (=SWDIO low level)

# 2 Flashing the firmware on RP2040

- do not connect your device to the controller.
- Connect RP2040 to USB cable (but not yet to the PC)
- while pressing on boot button on RP2040, connect USB cable to the pc and then release the boot button.
- look at the drives on your pc (e.g. with windows explorer). You should have a new device named RPI-RP2.
- copy (or drag and drop) file "generated/pico_base/pico/tsdz8_swd_logger.uf2" to RPI-RP2

Now the firmware is uploaded and the led on RP2040 should blink (blue meaning it runs but is not connected to the TSDZ8 controller)

# 3 Using the device.

- Disconnect the USB cable from the pc.
- insert your modified extension cable between the motor and the wheel speed sensor.
- connect your device to the cable (using the 4 pins connectors)
- power on the TSDZ8 as usual
- RP2040 led should blink green. It means it is recording the data.
- If you let it connected for a long time (perhaps 10 min) the led should blink red saying there no more space in the rp2040 to store more data
- disconnect the device from the TSDZ8 (IMPORTANT :  NEVER connect the device to the controller and to the PC at the same time)
- connect the device to the PC via USB.
- you should have a new device in the list of you drive (USB mass storage)
- dubble click on it and you will see a file .bin containing the data log.
- copy it on the pc (or drag and drop)
- open the file viewer.html
- select the log file and you should view the data
- you can then convert the data as a csv file if you want.

Note:  to erase the log file in the RP2040 :
- when it is connected to the motor or to the PC (BUT NEVER at the two similtaneously), press the boot button more then 2 seconds
- the l(connected to controler and recording).

# 4 Developper

- If you want to modify the firmware, you should use VSCODE and the rapsberry SDK for RP2040 (pico).
- to modify the html, the easiest is to ask "Claud IA" to modify it. Send it the current html file and explain what you would like to change.






Here the conversion applied on the recorded data and the units used in html or csv

Tableau des facteurs d'échelle exacts pour STRUCT_FIELDS

• seq (u32) : scale: 0.5 — compteur incrémenté deux fois par cycle (impair pendant l'écriture, pair à la fin).
• adc_torque_filtered (u16) : scale: 1.0, unité LSB — valeur ADC 10 bits filtrée.
• adc_pedal_torque_delta (u16) : scale: 0.5, unité kg (ou scale: 1.0, unité norm) — échelle normalisée interne 0..160 correspondant à 0..80 kg (1 unité = 0,5 kg ; soit 0,5 × 9,81 × 0,17 = 0,834 Nm par unité avec des manivelles de 170 mm).
• motor_speed_erps (u16) : scale: 15.0, unité rpm — MOTOR_POLE_PAIRS = 4 dans motor.c (erps => rpm : 15, car 60 / 4 = 15).
• battery_voltage_mv (u16) : scale: 0.001, unité V — ui16_battery_voltage_filtered_x1000 est déjà en mV.
• wheel_speed_x10 (u16) : scale: 0.1, unité km/h — stocké en dixièmes de km/h.
• imag2_max, mon_imag2_reg_max, mon_imag2_filt_max (u16) : scale: 0.04, unité A — fill_swd_data() applique déjà isqrt_u32(...) sur la valeur en comptes 12 bits (0,040 A par compte, soit 1000 = 40 A).
• mon_idc_max_15b (u16) : scale: 0.005, unité A — unité 15 bits (1 pas 10 bits = 0,16 A = 32 unités 15 bits, donc 0,16 / 32 = 0,005 A).
• lead_total_q8_8 (u16) : scale: 360 / 65536 (0.00549316), unité ° — angle complet en Q8.8 (65536 = 360°).
• adc_battery_current_target, adc_battery_current_max, adc_battery_current_filtered (u8) : scale: 0.16, unité A — BATTERY_CURRENT_PER_10_BIT_ADC_STEP_X100 = 16 (0,16 A par pas).
• duty_cycle_target, duty_cycle_actual (u8) : scale: 100 / 255 (0.392157), unité % — 0..255 représente 0..100 %.
• pedal_cadence_rpm (u8) : scale: 1.0, unité rpm.
• throttle_adc_in, assistance_1, assistance_2, riding_mode, throttle_virtual (u8) : scale: 1.0, brut.
• lead_base_total (u8) : scale: (32 * 360) / 65536 (0.17578125), unité ° — décalé de SH_LEAD_BASE = 5 (× 32) dans fill_swd_data().
• lead_corr (i8), mon_corr_min (i8), mon_corr_max (i8) : scale: (16 * 360) / 65536 (0.087890625), unité ° — signés, décalés de SH_LEAD_CORR = 4 (× 16).
• fw_lead_offset (u8, attention : passé de int8_t à uint8_t dans votre ebike_app.c !) : scale: (32 * 360) / 65536 (0.17578125), unité ° — non signé, décalé de SH_LEAD_FW = 5 (× 32).
• mon_psi_min_x10, mon_psi_max_x10 (i8) : scale: 0.2, unité ° — signés en dixièmes de degré décalés de SH_PSI = 1 (× 2 / 10 = 0,2°).
• current_protection_code, error_current_raw, mon_debug_in_foc, monitor_system_state, mon_debug_in_motor_current, reserve_u8 (u8) : scale: 1.0, brut.

This project allows to log about 30 data from TSDZ8 controller at a quite high speed (40Hz).
The data can then be converted to a csv file and/or analysed with a provided html program.

It uses a cheap RP2040 zero board and a level converter board. This board contains at least 2Mb flash. Part of it is used to store the firmware but about 1.5 Mb is free to record the TSDZ8 data. 

Total cost of this project is about 10€.


# 1. Hardware.

You need :
- a board like the rp2040 zero. 
- a board like a CJMCU 0108 (level shifter) because Rp2040 need 3.3V and not 5V tolerant while controller uses 5V signals.
- a wheel speed extension cable and a 4 pins connectors (male + female).

Cut the wheel speed extension cable. Reconnect all wires but add also a female connector on SWDIO, SWCLK, GND and 5V Vcc.
Insert this extension cable between the TSDZ8 and the speed sensor.

Wiring :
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
- copy (or drag and drop) file "tsdz8_swd_logger.uf2" to RPI-RP2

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
- open the file "log_viewer.html" provided in this repository
- select the log file and you should view the data
- you can then convert the data as a csv file if you want.

Note:  to erase the log file in the RP2040 :
- when it is connected to the motor or to the PC (BUT NEVER at the two similtaneously), press the boot button more then 2 seconds
- the led will flash violet for 1 or 2 second while erasing.

Meaning of the colors:
- blue = not connected to TSDZ8 controller
- green = connected to TSDZ8 controller, writing TSDZ8 data into RP2040 flash
- red = connected to TSDZ8 controller but no space anymore in the flash
- violet = erasing the last log data

# 4 Developper

- If you want to modify the firmware, you should use VSCODE and the rapsberry SDK for RP2040 (pico).
- to modify the html, the easiest is to ask "Google IA - Gemini" to modify it. Send it the current html file and explain what you would like to change. If required, send also ebike_app.c, systick.c from TSDZ8 860C project.







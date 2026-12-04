VoiceStick SF32 factory kit

Power the board separately. Connect a 3.3 V UART adapter: RX to TP1, TX to TP2,
GND to TP3. Leave the adapter's VCC disconnected. Activate SiFli SDK v2.5.2,
then run this command from the extracted kit:

python provision.py --build images --port /dev/ttyUSB0

Wait for the station to confirm the fast-TX patch for the board UUID and show
the dim green confirmation light. Set aside boards that report a patch fault.
Add --once to stop after one board.

简体中文

给目标板单独供电。连接 3.3 V 串口转换器：RX 接 TP1、TX 接 TP2、GND 接 TP3，
不接转换器的 VCC。激活 SiFli SDK v2.5.2，在解压后的目录运行：

python provision.py --build images --port /dev/ttyUSB0

工位按板子 UUID 确认快速发送补丁生效。看到放行信息和暗绿色确认灯后再换板。
遇到补丁未确认的提示，请隔离该板。只烧一块板时可添加 --once。

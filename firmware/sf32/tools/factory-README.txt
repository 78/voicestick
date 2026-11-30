VoiceStick SF32 factory kit

Power the board separately. Connect a 3.3 V UART adapter: RX to TP1, TX to TP2,
GND to TP3. Leave the adapter's VCC disconnected. Activate SiFli SDK v2.5.2,
then run this command from the extracted kit:

python provision.py --build images --port /dev/ttyUSB0

Wait for verification and the dim green confirmation light before swapping boards.
Add --once to stop after one board.

简体中文

给目标板单独供电。连接 3.3 V 串口转换器：RX 接 TP1、TX 接 TP2、GND 接 TP3，
不接转换器的 VCC。激活 SiFli SDK v2.5.2，在解压后的目录运行：

python provision.py --build images --port /dev/ttyUSB0

等待校验完成、暗绿色确认灯亮起后再换板。只烧一块板时可添加 --once。

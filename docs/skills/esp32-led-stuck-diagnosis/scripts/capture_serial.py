"""后台串口捕获：把指定串口在时间窗口内的原始输出落盘，供故障复现后回读。

用法: python capture_serial.py [PORT] [SECONDS] [OUTFILE]
默认: COM7 180 capture.log
依赖: pyserial（ESP-IDF venv 自带）。
"""
import serial, sys, time

port = sys.argv[1] if len(sys.argv) > 1 else "COM7"
dur  = float(sys.argv[2]) if len(sys.argv) > 2 else 180
out  = sys.argv[3] if len(sys.argv) > 3 else "capture.log"

s = serial.Serial(port, 115200, timeout=1)
end = time.time() + dur
with open(out, "wb") as f:
    while time.time() < end:
        data = s.read(4096)
        if data:
            f.write(data)
            f.flush()
s.close()
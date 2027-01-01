#!/usr/bin/env python3
"""Open a 480x320 animated test window for trying the region-capture source.

Run:  DISPLAY=:101 python3 tools/test_window.py
"""
import math
import time
import tkinter as tk

W, H = 480, 320
root = tk.Tk()
root.title("DeskCast Capture Test")
root.geometry(f"{W}x{H}+80+80")
canvas = tk.Canvas(root, width=W, height=H, highlightthickness=0)
canvas.pack()


def draw_bg():
    for i in range(16):
        r = int(100 + 90 * math.sin(i / 3))
        g = int(110 + 90 * math.sin(i / 4))
        b = int(170 + 70 * math.sin(i / 5))
        canvas.create_rectangle(i * 30, 0, (i + 1) * 30, H, fill=f"#{r:02x}{g:02x}{b:02x}", outline="")

draw_bg()


def draw():
    t = time.time()
    canvas.delete("dyn")
    canvas.create_rectangle(0, 100, W, 215, fill="#0b1020", outline="", tags="dyn")
    canvas.create_text(W / 2, 150, text=time.strftime("%H:%M:%S"), fill="white",
                       font=("DejaVu Sans", 46, "bold"), tags="dyn")
    canvas.create_text(W / 2, 197, text="window capture test 480x320", fill="#4cc2ff",
                       font=("DejaVu Sans", 14), tags="dyn")
    x = int(40 + 400 * (0.5 + 0.5 * math.sin(t * 2.2)))
    canvas.create_rectangle(x - 16, 250, x + 16, 282, fill="#ff9630", outline="", tags="dyn")
    root.after(80, draw)


draw()
root.mainloop()

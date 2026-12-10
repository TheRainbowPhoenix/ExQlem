# Execute inside the real SH PythonExtra interpreter, not on the host.
import gint

assert sum(i * i for i in range(10)) == 285
print("HELLO FROM PYTHONEXTRA SH4")
gint.dclear(0x07ff)
gint.drect(8, 8, 31, 31, 0xf81f)
gint.dupdate()
# Preserve the framebuffer until the host has checked it.
while True:
    pass

import sys, h5py
f = h5py.File("demo/sim.h5", "r")
print("open ok", f["run1/temperature"].shape)
if sys.argv[1] == "close":
    f.close()
print("exiting")

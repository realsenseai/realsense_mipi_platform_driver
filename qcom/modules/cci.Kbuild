# Out-of-tree build of the Qualcomm CCI I2C controller driver (RSDEV-15171).
#
# One source file, tristate in the kernel. DKMS installs it to updates/dkms/,
# which depmod prefers over kernel/, so it replaces the in-tree
# i2c-qcom-cci.ko the same way the CAMSS fork replaces qcom-camss.ko.

obj-m += i2c-qcom-cci.o

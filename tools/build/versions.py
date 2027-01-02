"""Independent package numbers and public names of the two build targets.

Numbers are wire fields. Only a verified build of the corresponding component
can use its public name. Never infer a name from a device number alone.
"""
PREBOOT, PREBOOT_NAME = 2, '1.1'
TARGET, NATIVE_NAME = 2, '2.0'

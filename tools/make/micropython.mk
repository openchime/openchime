# MicroPython's generated headers (tools/make/deps.mk): the names its sources
# use, its modules and its roots, collected from the sources by its own rules
# and scripts, which are Python. Run by itself, not included with the others:
# MicroPython's rules are a makefile of their own.
#   make -f tools/make/micropython.mk BUILD=<folder>     into <folder>/genhdr/
TOP_DIR := external/micropython
include $(TOP_DIR)/py/mkenv.mk
include $(TOP)/py/py.mk
CFLAGS += -std=gnu11 -w -I. -Ilibs/pykit/src -Ilibs/pykit/src/pyk -I$(TOP) -I$(TOP)/ports/embed -I$(BUILD)
vpath mpconfigport.h libs/pykit/src/pyk
SRC_QSTR += extmod/modjson.c extmod/modre.c extmod/modbinascii.c extmod/modhashlib.c
all: $(addprefix $(BUILD)/genhdr/,qstrdefs.generated.h moduledefs.h root_pointers.h mpversion.h)
include $(TOP)/py/mkrules.mk

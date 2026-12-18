# Builds libfpp-PortReporter.so on the board, against the FPP source that is
# installed there. FPP runs this through scripts/fpp_install.sh.
# The unit tests have their own makefile and need no FPP: make -C test

SRCDIR ?= /opt/fpp/src
include ${SRCDIR}/makefiles/common/setup.mk
include $(SRCDIR)/makefiles/platform/*.mk

all: libfpp-PortReporter.$(SHLIB_EXT)
debug: all

OBJECTS_fpp_PortReporter_so += \
	src/PortReporterPlugin.o \
	src/CurrentReader.o \
	src/FrameSums.o \
	src/PortMap.o \
	src/Payload.o \
	src/SeqFile.o \
	src/SeqFolder.o
LIBS_fpp_PortReporter_so += -L${SRCDIR} -lfpp -ljsoncpp

src/%.o: src/%.cpp Makefile $(wildcard src/*.h)
	$(CCACHE) $(CC) $(CFLAGS) $(CXXFLAGS) $(CXXFLAGS_$@) -I${SRCDIR} -Isrc -c $< -o $@

libfpp-PortReporter.$(SHLIB_EXT): $(OBJECTS_fpp_PortReporter_so) ${SRCDIR}/libfpp.$(SHLIB_EXT)
	$(CCACHE) $(CC) -shared $(CFLAGS_$@) $(OBJECTS_fpp_PortReporter_so) $(LIBS_fpp_PortReporter_so) $(LDFLAGS) -o $@

clean:
	rm -f libfpp-PortReporter.$(SHLIB_EXT) $(OBJECTS_fpp_PortReporter_so) $(OBJECTS_fpp_PortReporter_so:.o=.d)

.PHONY: all debug clean

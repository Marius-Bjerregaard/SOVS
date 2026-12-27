# Host tests for the SOVS layer. Builds upstream's e-Golf sources and mocks
# (from the ovms submodule, unmodified) together with the layer.
UP  := ../../../ovms/vehicle/OVMS.V3/components/vehicle_vwegolf
CXX := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -g \
            -DVWEGOLF_NATIVE_TEST \
            -I$(UP)/tests/mock -I$(UP)/tests -I$(UP)/src -I../src -Imock \
            -include $(UP)/tests/mock/mock_ovms.hpp -include mock/sovs_mock.hpp

SRC := $(UP)/tests/mock/mock_ovms.cpp \
       $(UP)/src/vehicle_vwegolf.cpp \
       $(UP)/src/vehicle_vwegolf_bat_ctrl.cpp \
       $(UP)/src/bap/bap.cpp \
       $(UP)/src/egolf/battery_control.cpp \
       $(UP)/src/vehicle_vwegolf_obd.cpp \
       $(UP)/src/egolf/variant.cpp \
       $(UP)/src/egolf/bms.cpp \
       $(UP)/src/egolf/charger.cpp \
       $(UP)/src/egolf/ident.cpp \
       ../src/vehicle_vwegolf_sovs.cpp \
       ../src/sovs_climate.cpp \
       ../src/sovs_extras.cpp \
       ../src/sovs_auto.cpp \
       ../src/sovs_frost.cpp \
       test_main.cpp \
       test_commands.cpp \
       test_climate_run.cpp \
       test_extras.cpp \
       test_auto.cpp \
       test_frost.cpp

all: test

test: $(SRC) ../src/vehicle_vwegolf_sovs.h
	$(CXX) $(CXXFLAGS) $(SRC) -o $@
	./$@

clean:
	rm -f test
	rm -rf test.dSYM

.PHONY: all clean

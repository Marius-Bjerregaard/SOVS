#
# SOVS layer on top of the official VW e-Golf vehicle module (vehicle type VWEGS).
# Needs CONFIG_OVMS_VEHICLE_VWEGOLF (it inherits from OvmsVehicleVWeGolf).
#
ifdef CONFIG_OVMS_VEHICLE_VWEGOLF
COMPONENT_ADD_INCLUDEDIRS:=src
COMPONENT_SRCDIRS:=src
COMPONENT_ADD_LDFLAGS = -Wl,--whole-archive -l$(COMPONENT_NAME) -Wl,--no-whole-archive
endif

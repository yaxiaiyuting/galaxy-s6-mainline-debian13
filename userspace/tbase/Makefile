CROSS_COMPILE ?= aarch64-linux-gnu-
CXX := $(CROSS_COMPILE)g++
CC  := $(CROSS_COMPILE)gcc

BASE_DIR := MobiCoreDriverLib
OUT_DIR  := build

COMMON_INCS := \
	-Iinclude/Public \
	-Icommon/LogWrapper \
	-Icommon/MobiCore/inc \
	-Icommon/MobiCore/inc/McLib \
	-I$(BASE_DIR) \
	-I$(BASE_DIR)/Common \
	-I$(BASE_DIR)/ClientLib/public \
	-I$(BASE_DIR)/ClientLib/public/GP \
	-I$(BASE_DIR)/Daemon/public \
	-I$(BASE_DIR)/Kernel \
	-I$(BASE_DIR)/Kernel/Platforms/Generic \
	-I$(BASE_DIR)/Registry \
	-I$(BASE_DIR)/Registry/Public

CXXFLAGS_COMMON := -O2 -g -std=gnu++11 -fPIC -Wall -Wno-unused-variable \
	-Wno-unused-but-set-variable -Wno-format -Wno-sign-compare \
	-include $(BASE_DIR)/buildTag.h $(COMMON_INCS)

# Static-link libstdc++ and libgcc so binaries run cleanly on Debian 13 (GCC 14)
LDFLAGS_COMMON := -static-libstdc++ -static-libgcc -lpthread

# --- libMcRegistry.so ---
REG_SRCS := \
	$(BASE_DIR)/Registry/Registry.cpp \
	$(BASE_DIR)/Common/CMutex.cpp \
	$(BASE_DIR)/Common/Connection.cpp \
	$(BASE_DIR)/Common/CSemaphore.cpp
REG_OBJS := $(patsubst %.cpp,$(OUT_DIR)/reg/%.o,$(REG_SRCS))

# --- libMcClient.so ---
CLIENT_SRCS := \
	$(BASE_DIR)/ClientLib/Device.cpp \
	$(BASE_DIR)/ClientLib/ClientLib.cpp \
	$(BASE_DIR)/ClientLib/Session.cpp \
	$(BASE_DIR)/ClientLib/GP/tee_client_api.cpp \
	$(BASE_DIR)/Common/CMutex.cpp \
	$(BASE_DIR)/Common/Connection.cpp \
	$(BASE_DIR)/Kernel/CKMod.cpp \
	$(BASE_DIR)/Kernel/Platforms/Generic/CMcKMod.cpp
CLIENT_OBJS := $(patsubst %.cpp,$(OUT_DIR)/client/%.o,$(CLIENT_SRCS))

# --- mcDriverDaemon ---
DAEMON_INCS := \
	-I$(BASE_DIR)/Daemon \
	-I$(BASE_DIR)/Daemon/Device \
	-I$(BASE_DIR)/Daemon/Device/public \
	-I$(BASE_DIR)/Daemon/Device/Platforms/Generic \
	-I$(BASE_DIR)/Daemon/Server \
	-I$(BASE_DIR)/Daemon/Server/public \
	-I$(BASE_DIR)/Daemon/FSD \
	-I$(BASE_DIR)/Daemon/FSD/public

DAEMON_SRCS := \
	$(BASE_DIR)/Daemon/MobiCoreDriverDaemon.cpp \
	$(BASE_DIR)/Daemon/Device/DeviceIrqHandler.cpp \
	$(BASE_DIR)/Daemon/Device/DeviceScheduler.cpp \
	$(BASE_DIR)/Daemon/Device/TAExitHandler.cpp \
	$(BASE_DIR)/Daemon/Device/MobiCoreDevice.cpp \
	$(BASE_DIR)/Daemon/Device/NotificationQueue.cpp \
	$(BASE_DIR)/Daemon/Device/TrustletSession.cpp \
	$(BASE_DIR)/Daemon/Device/Platforms/Generic/TrustZoneDevice.cpp \
	$(BASE_DIR)/Daemon/Server/Server.cpp \
	$(BASE_DIR)/Daemon/Server/NetlinkServer.cpp \
	$(BASE_DIR)/Daemon/FSD/FSD.cpp \
	$(BASE_DIR)/Common/CMutex.cpp \
	$(BASE_DIR)/Common/Connection.cpp \
	$(BASE_DIR)/Common/NetlinkConnection.cpp \
	$(BASE_DIR)/Common/CSemaphore.cpp \
	$(BASE_DIR)/Common/CThread.cpp \
	$(BASE_DIR)/Registry/PrivateRegistry.cpp \
	$(BASE_DIR)/Kernel/CKMod.cpp \
	$(BASE_DIR)/Kernel/Platforms/Generic/CMcKMod.cpp
DAEMON_OBJS := $(patsubst %.cpp,$(OUT_DIR)/daemon/%.o,$(DAEMON_SRCS))

.PHONY: all clean

all: $(OUT_DIR)/libMcRegistry.so $(OUT_DIR)/libMcClient.so $(OUT_DIR)/mcDriverDaemon

$(OUT_DIR)/reg/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS_COMMON) -DLOG_TAG=\"McRegistry\" -c $< -o $@

$(OUT_DIR)/libMcRegistry.so: $(REG_OBJS)
	$(CXX) -shared -Wl,-soname,libMcRegistry.so $^ -o $@ $(LDFLAGS_COMMON)

$(OUT_DIR)/client/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS_COMMON) -DNDEBUG -fvisibility=hidden -fvisibility-inlines-hidden \
		-DLOG_TAG=\"McClient\" -DTBASE_API_LEVEL=5 -c $< -o $@

$(OUT_DIR)/libMcClient.so: $(CLIENT_OBJS)
	$(CXX) -shared -Wl,-soname,libMcClient.so $^ -o $@ $(LDFLAGS_COMMON)

$(OUT_DIR)/daemon/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS_COMMON) $(DAEMON_INCS) \
		-DLOG_TAG=\"McDaemon\" -DTBASE_API_LEVEL=3 -c $< -o $@

$(OUT_DIR)/mcDriverDaemon: $(DAEMON_OBJS) $(OUT_DIR)/libMcClient.so $(OUT_DIR)/libMcRegistry.so
	$(CXX) $(DAEMON_OBJS) -L$(OUT_DIR) -Wl,-rpath,'$$ORIGIN' -Wl,-rpath,/usr/local/lib \
		-lMcClient -lMcRegistry -o $@ $(LDFLAGS_COMMON)

clean:
	rm -rf $(OUT_DIR)

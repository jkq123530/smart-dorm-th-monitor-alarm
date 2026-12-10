CC ?= gcc
CFLAGS ?= -std=gnu11 -O2 -g -Wall -Wextra
CPPFLAGS += -D_GNU_SOURCE -Igateway/include
LDLIBS ?= -lsqlite3 -lpthread

BUILD := build
OBJDIR := $(BUILD)/obj

GW_SRCS := $(wildcard gateway/src/*.c)
GW_OBJS := $(patsubst gateway/src/%.c,$(OBJDIR)/%.o,$(GW_SRCS))
SIM_OBJ := $(OBJDIR)/sim_node.o

.PHONY: all clean run sim help

all: $(BUILD)/gateway $(BUILD)/sim_node

$(BUILD)/gateway: $(GW_OBJS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(GW_OBJS) -o $@ $(LDLIBS)

$(BUILD)/sim_node: $(SIM_OBJ)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(SIM_OBJ) -o $@ $(LDLIBS)

$(OBJDIR)/%.o: gateway/src/%.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJDIR)/sim_node.o: tools/sim_node.c | $(OBJDIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJDIR):
	@mkdir -p $(OBJDIR)

run: $(BUILD)/gateway
	./$(BUILD)/gateway -c config/gateway.conf

sim: $(BUILD)/sim_node
	./$(BUILD)/sim_node -n 3 -g 127.0.0.1 -p 9000 -u 5000 -b 5001

clean:
	rm -rf $(BUILD)

help:
	@echo "make          编译网关与模拟节点"
	@echo "make run      前台运行网关"
	@echo "make sim      启动 3 个模拟节点（需网关已运行）"
	@echo "make clean    清理构建产物"

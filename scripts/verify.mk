# Build rules used by scripts/verify.sh.
# Parallel + incremental compilation with proper header dependency tracking
# (-MMD). Kept separate from CMakeLists.txt so verify.sh needs no configure step.
CXX ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra -Werror -pthread
BUILD ?= build

CORE_SRC := src/json.cpp src/http.cpp src/llm_client.cpp src/agent.cpp src/web_server.cpp \
            src/model_check.cpp src/api_auth.cpp src/task_store.cpp src/cli.cpp src/task_runner.cpp \
            src/api_v1.cpp src/pi_invoker.cpp src/harness.cpp src/cron.cpp src/run_cmd.cpp \
            src/git_work.cpp src/schedule_store.cpp src/model_select.cpp src/session_store.cpp
ALL_SRC := $(CORE_SRC) src/main.cpp tests/test_core.cpp tests/test_api.cpp

# Sources have unique basenames, so flat object names are collision-free.
OBJS      := $(addprefix $(BUILD)/obj/,$(addsuffix .o,$(basename $(notdir $(ALL_SRC)))))
DEPS      := $(OBJS:.o=.d)
CORE_OBJS := $(addprefix $(BUILD)/obj/,$(addsuffix .o,$(basename $(notdir $(CORE_SRC)))))

# Pattern rule prereqs are bare basenames; tell make where to find them.
vpath %.cpp src tests

.PHONY: all
all: $(BUILD)/local-agent-core $(BUILD)/test_core $(BUILD)/test_api

$(BUILD)/obj/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Iinclude -MMD -MP -MF $(BUILD)/obj/$*.d -c $< -o $@

$(BUILD)/local-agent-core: $(CORE_OBJS) $(BUILD)/obj/main.o
	$(CXX) $(CXXFLAGS) -o $@ $^ -lsqlite3

$(BUILD)/test_core: $(CORE_OBJS) $(BUILD)/obj/test_core.o
	$(CXX) $(CXXFLAGS) -o $@ $^ -lsqlite3

$(BUILD)/test_api: $(CORE_OBJS) $(BUILD)/obj/test_api.o
	$(CXX) $(CXXFLAGS) -o $@ $^ -lsqlite3

-include $(DEPS)

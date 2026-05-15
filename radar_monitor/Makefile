CC       = gcc
CFLAGS   = -Wall -Wextra -O2 -std=c99
LDFLAGS  = -ljansson -lpthread

SRCDIR   = src
TESTDIR  = test

SRCS     = $(SRCDIR)/main.c $(SRCDIR)/protocol.c $(SRCDIR)/radar_conn.c $(SRCDIR)/radar_pool.c $(SRCDIR)/heartbeat.c
OBJS     = $(SRCS:.c=.o)

TARGET   = radar_monitor
TEST_SRC = $(TESTDIR)/test_protocol.c $(SRCDIR)/protocol.c
TEST_TGT = test_protocol

.PHONY: all clean test

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(SRCDIR)/%.o: $(SRCDIR)/%.c $(SRCDIR)/*.h
	$(CC) $(CFLAGS) -c -o $@ $<

test: $(TEST_TGT)
	./$(TEST_TGT)

$(TEST_TGT): $(TEST_SRC) $(SRCDIR)/protocol.h
	$(CC) $(CFLAGS) -o $@ $(TEST_SRC) $(LDFLAGS)

clean:
	rm -f $(OBJS) $(TARGET) $(TEST_TGT)

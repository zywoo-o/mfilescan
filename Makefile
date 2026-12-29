CC      = gcc
CFLAGS  = -Wall -O2 -pthread
TARGET  = mfilescan
SRCS    = src/main.c src/worker.c
OBJS    = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

%.o: %.c src/common.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET) report.txt

.PHONY: all clean

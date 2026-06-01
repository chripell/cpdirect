CC = gcc
CFLAGS = -Wall -Wextra -O3 -g -D_GNU_SOURCE
TARGET = cpdirect
SRCS = cpdirect.c sha256.c
OBJS = $(SRCS:.c=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $(TARGET) $(OBJS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean

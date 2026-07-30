CC := gcc
CFLAGS := -Wall -Werror
LDLIBS := -lcap -lseccomp
TARGET := contained

.PHONY: all clean

all: $(TARGET)

$(TARGET): contained.c
	$(CC) $(CFLAGS) $< -o $@ $(LDLIBS)

clean:
	rm -f $(TARGET)

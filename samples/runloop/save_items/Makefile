.DEFAULT_GOAL := all
CC ?= cc
ROOT := ../../..
TARGET := save_items_test
SCOPE_TARGET := save_items_scope_test
EXE ?=
SOURCES := save_items_test.c $(ROOT)/save_items.c \
           $(ROOT)/libretro-common/file/file_path.c \
           $(ROOT)/libretro-common/lists/string_list.c \
           $(ROOT)/libretro-common/compat/compat_strl.c \
           $(ROOT)/libretro-common/compat/compat_posix_string.c \
           $(ROOT)/libretro-common/encodings/encoding_crc32.c \
           $(ROOT)/libretro-common/encodings/encoding_utf.c \
           $(ROOT)/libretro-common/features/features_cpu.c \
           $(ROOT)/libretro-common/time/rtime.c
# save_items_io_test: save.c's item reads and writes over real files;
# it includes save.c and save_items.c.
include save_io_sources.mk
IO_TARGET := save_items_io_test
IO_NT_TARGET := save_items_io_test_nothreads
IO_RAW_TARGET := save_items_io_test_raw
IO_RAW_NT_TARGET := save_items_io_test_raw_nothreads
IO_SOURCES := save_items_io_test.c $(SAVE_IO_SOURCES)
CFLAGS += -std=gnu89 -Wall -g -O1 \
          -I$(ROOT) -I$(ROOT)/libretro-common/include
# The header alone, held to the C89 the C89_BUILD lane uses.
C89_CFLAGS := -std=c89 -pedantic -Werror=pedantic -Wall -Wextra -Werror \
              -Wno-long-long -I$(ROOT)/libretro-common/include
# clang -std=c89 -pedantic flags the _Bool that stdbool.h gives libretro.h.
ifneq ($(findstring clang,$(shell $(CC) --version 2>/dev/null)),)
C89_CFLAGS += -Wno-c99-extensions
endif

ifneq ($(SANITIZER),)
CFLAGS += -fsanitize=$(SANITIZER) -fno-omit-frame-pointer
LDFLAGS += -fsanitize=$(SANITIZER)
endif

SCOPE_SOURCES := $(filter-out save_items_test.c,$(SOURCES)) \
                 $(ROOT)/core_option_manager.c \
                 $(LRC)/file/config_file.c $(LRC)/file/config_file_io.c \
                 $(LRC)/file/config_file_userdata.c \
                 $(LRC)/lists/nested_list.c \
                 $(filter-out $(SOURCES),$(SAVE_IO_SOURCES)) \
                 $(ROOT)/save_items_scope.c save_items_scope_test.c

all: $(TARGET)$(EXE) $(IO_TARGET)$(EXE) $(IO_NT_TARGET)$(EXE) $(SCOPE_TARGET)$(EXE)

$(SCOPE_TARGET)$(EXE): $(SCOPE_SOURCES) $(ROOT)/save_items_scope.h \
                      $(ROOT)/save_items.h $(ROOT)/core_option_manager.h
	$(CC) $(CFLAGS) $(IO_CFLAGS) $(SCOPE_SOURCES) \
	      $(LDFLAGS) $(IO_LDFLAGS) -o $@

save_items_header.o: save_items_header.c $(ROOT)/libretro-common/include/libretro.h
	$(CC) $(C89_CFLAGS) -c save_items_header.c -o $@

$(TARGET)$(EXE): $(SOURCES) save_items_header.o $(ROOT)/save_items.h \
                 $(ROOT)/libretro-common/include/libretro.h
	$(CC) $(CFLAGS) $(SOURCES) save_items_header.o $(LDFLAGS) -o $@

$(IO_RAW_TARGET)$(EXE) $(IO_RAW_NT_TARGET)$(EXE): IO_CFLAGS += -UHAVE_COMPRESSION

$(IO_TARGET)$(EXE) $(IO_RAW_TARGET)$(EXE): $(IO_SOURCES) $(IO_THREAD_SOURCES) save_io_stubs.h \
                    save_io_sources.mk $(ROOT)/save.c \
                    $(ROOT)/save_items.c $(ROOT)/save_items.h $(ROOT)/save_find.h \
                    $(ROOT)/autosave.h
	$(CC) $(CFLAGS) $(IO_CFLAGS) -DHAVE_THREADS $(IO_SOURCES) \
	      $(IO_THREAD_SOURCES) $(LDFLAGS) $(IO_LDFLAGS) -lpthread -o $@

$(IO_NT_TARGET)$(EXE) $(IO_RAW_NT_TARGET)$(EXE): $(IO_SOURCES) save_io_stubs.h save_io_sources.mk \
                       $(ROOT)/save.c $(ROOT)/save_items.c \
                       $(ROOT)/save_items.h $(ROOT)/save_find.h $(ROOT)/autosave.h
	$(CC) $(CFLAGS) $(IO_CFLAGS) $(IO_SOURCES) $(LDFLAGS) $(IO_LDFLAGS) \
	      -o $@

check: all
	./$(TARGET)$(EXE)
	./$(IO_TARGET)$(EXE)
	./$(IO_NT_TARGET)$(EXE)
	./$(SCOPE_TARGET)$(EXE)

check-no-compression: $(IO_RAW_TARGET)$(EXE) $(IO_RAW_NT_TARGET)$(EXE)
	./$(IO_RAW_TARGET)$(EXE)
	./$(IO_RAW_NT_TARGET)$(EXE)

clean:
	rm -f $(TARGET) $(TARGET).exe $(TARGET).pdb save_items_header.o
	rm -f $(IO_TARGET) $(IO_TARGET).exe $(IO_NT_TARGET) $(IO_NT_TARGET).exe
	rm -f $(IO_RAW_TARGET)$(EXE) $(IO_RAW_NT_TARGET)$(EXE)
	rm -f $(SCOPE_TARGET) $(SCOPE_TARGET).exe
	rm -rf s cfg

.PHONY: all check check-no-compression clean

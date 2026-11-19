# Ruleset archives. Protocol headers come from the protocol repo.
# sim_event.h is the shared log record. ecs.h stays inside ruleset6.
CC := cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -Iinclude -Iruleset6

.PHONY: all test clean

all: build/libruleset6.a

build:
	mkdir -p build

# ruleset6 includes "ecs.h". -Iruleset6 selects that directory.
RULESET6_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -Iinclude -Iruleset6

build/libruleset6.a: ruleset6/ruleset6.c ruleset6/ecs.h include/sim_event.h | build
	$(CC) $(RULESET6_CFLAGS) -c -o build/ruleset6.o ruleset6/ruleset6.c
	ar rcs $@ build/ruleset6.o

build/ruleset6_test: ruleset6/ruleset6_test.c ruleset6/ruleset6.c ruleset6/ecs.h include/sim_event.h | build
	$(CC) $(RULESET6_CFLAGS) -DRULESET6_TEST -o $@ ruleset6/ruleset6_test.c ruleset6/ruleset6.c

test: build/ruleset6_test
	./build/ruleset6_test

clean:
	rm -rf build

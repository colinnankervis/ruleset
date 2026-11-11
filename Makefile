# Ruleset archives. Protocol headers come from the protocol repo.
# sim_event.h is the shared log record. ecs.h stays inside ruleset5.
CC := cc
CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -Iinclude -Iruleset5

.PHONY: all test clean

all: build/libruleset5.a build/libruleset6.a build/map_creator build/map5_5_to_map5_6

build:
	mkdir -p build

build/libruleset5.a: ruleset5/ruleset5.c ruleset5/ecs.h include/sim_event.h | build
	$(CC) $(CFLAGS) -c -o build/ruleset5.o ruleset5/ruleset5.c
	ar rcs $@ build/ruleset5.o

# ruleset6 includes "ecs.h". -Iruleset6 must win over -Iruleset5.
RULESET6_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -I../protocol -Iinclude -Iruleset6

build/libruleset6.a: ruleset6/ruleset6.c ruleset6/ecs.h include/sim_event.h | build
	$(CC) $(RULESET6_CFLAGS) -c -o build/ruleset6.o ruleset6/ruleset6.c
	ar rcs $@ build/ruleset6.o

build/ruleset6_test: ruleset6/ruleset6_test.c ruleset6/ruleset6.c ruleset6/ecs.h include/sim_event.h | build
	$(CC) $(RULESET6_CFLAGS) -DRULESET6_TEST -o $@ ruleset6/ruleset6_test.c ruleset6/ruleset6.c

build/ruleset5_test: ruleset5/ruleset5_test.c ruleset5/ruleset5.c ruleset5/ecs.h include/sim_event.h | build
	$(CC) $(CFLAGS) -DRULESET5_TEST -o $@ ruleset5/ruleset5_test.c ruleset5/ruleset5.c

build/map_creator: ruleset5/map_creator.c | build
	$(CC) $(CFLAGS) -o $@ ruleset5/map_creator.c

build/map5_5_to_map5_6: ruleset5/map5_5_to_map5_6.c | build
	$(CC) $(CFLAGS) -o $@ ruleset5/map5_5_to_map5_6.c

test: build/ruleset5_test build/ruleset6_test build/map_creator
	./build/ruleset5_test
	./build/ruleset6_test

clean:
	rm -rf build

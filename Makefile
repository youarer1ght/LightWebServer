export
CC=g++
LD=g++
INCLUDE=-I $(shell pwd)/include -I $(shell pwd)/src/include
CF=-O2 -std=c++17 -pthread -Wall -Wextra -Wshadow -MMD -MP
CFLAG=${CF} ${INCLUDE}
LDFLAGS=-pthread

.PHONY: all clean test
all:
	${MAKE} -C lib all
	${MAKE} -C src all
	@echo ""
	@echo "Build Finished OK"

test: all
	python3 test/integration_test.py

clean:
	${MAKE} -C lib clean
	${MAKE} -C src clean
	rm -f server
	@echo ""
	@echo "Clean Finished"

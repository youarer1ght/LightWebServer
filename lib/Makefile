SRC=$(sort $(wildcard *.cpp))
OBJ=$(patsubst %.cpp,%.o,$(SRC))
DEP=$(patsubst %.cpp,%.d,$(SRC))

.PHONY: all clean
all: $(OBJ)

%.o: %.cpp
	${CC} ${CFLAG} -c $< -o $@

-include $(DEP)

clean:
	rm -f *.o *.d

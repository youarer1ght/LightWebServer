SRC=$(sort $(wildcard *.cpp))
OBJ=$(patsubst %.cpp,%.o,$(SRC))
DEP=$(patsubst %.cpp,%.d,$(SRC))
LIB_OBJ=$(sort $(wildcard ../../lib/*.o))
TARGET=../../server

.PHONY: all clean
all: $(TARGET)

$(TARGET): $(OBJ) $(LIB_OBJ)
	${LD} $(LIB_OBJ) $(OBJ) ${LDFLAGS} -o $@

%.o: %.cpp
	${CC} ${CFLAG} -c $< -o $@

-include $(DEP)

clean:
	rm -f *.o *.d

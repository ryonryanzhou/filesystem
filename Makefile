all: fs

fs: fs.o
	gcc -std=c11 -Wall -Werror -o fs fs.o

compile: fs.o

fs.o: fs.c fs-sim.h
	gcc -std=c11 -Wall -Werror -c fs.c -o fs.o

clean:
	rm -f fs.o fs

.PHONY: all compile clean

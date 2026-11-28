CC = gcc
CFLAGS = -Wall -Wextra -pthread

all: central estafeta gerador

central: src/central.c src/central.h src/protocolo.h src/utils.c src/utils.h
	$(CC) $(CFLAGS) src/central.c src/utils.c -o central

estafeta: src/estafeta.c src/estafeta.h src/protocolo.h src/utils.c src/utils.h
	$(CC) $(CFLAGS) src/estafeta.c src/utils.c -o estafeta

gerador: src/gerador.c src/protocolo.h src/utils.c src/utils.h
	$(CC) $(CFLAGS) src/gerador.c src/utils.c -o gerador

clean:
	rm -f central estafeta gerador

.PHONY: all clean

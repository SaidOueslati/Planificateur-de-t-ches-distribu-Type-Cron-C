# ==============================
# Makefile du projet erraid-tadmor
# ==============================

CC = gcc
CFLAGS = -Wall -Wextra -std=c99 -O2

.PHONY: all clean distclean 

# Cibles par défaut
all: erraid

# Compilation du démon erraid
erraid: erraid.o
	$(CC) $(CFLAGS) -o erraid erraid.o

# Compilation du client tadmor (à faire plus tard)
tadmor: tadmor.o
	$(CC) $(CFLAGS) -o tadmor tadmor.o

# Règle générique pour les fichiers .o
%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# Nettoyage
clean:
	rm -f *.o

distclean: clean
	rm -f erraid tadmor

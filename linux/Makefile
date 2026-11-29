CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-format-zero-length -fsanitize=address,undefined
SRC = plat_mock.c ../core/hozon.c ../core/http.c ../core/sha256.c

hozon-cli: $(SRC) ../core/*.h
	$(CC) $(CFLAGS) -o $@ $(SRC) -lcurl

clean:
	rm -f hozon-cli

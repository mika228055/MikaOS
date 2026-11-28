make clean
M=$HOME/musl32

compile_userprogram() {
    local file=$1
    gcc -m32 -c -O2 -march=i686 -mno-sse -mno-sse2 -mno-mmx -fno-stack-protector -fno-pie \
    -nostdinc -isystem $M/include -isystem "$(gcc -m32 -print-file-name=include)" \
    "$file.c" -o "$file.o"

    ld -m elf_i386 -static -nostdlib -o "$file.elf" \
    $M/lib/crt1.o $M/lib/crti.o "$file.o" $M/lib/libc.a \
    "$(gcc -m32 -print-libgcc-file-name)" $M/lib/crtn.o
}

compile_userprogram "init"
sudo mount -v disk.img ./mnt
sudo cp -v init.elf ./mnt/init
sudo umount -v ./mnt
make
make run
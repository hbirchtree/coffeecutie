# GameCube test rig tools

## netboot

`GCNetboot` fetches a DOL from the host over the broadband adapter and runs
it, so a new build reaches the console without moving SD cards. Build it and
put `GCNetboot.dol` where Swiss boots it from:

```sh
./cb build console:powerpc-eabi:cube:rel/GCNetboot
# multi_build/console-powerpc-eabi-cube/bin/GCNetboot.dol
```

On the host, serve the DOL to run:

```sh
tools/gamecube/netboot/serve.py \
    multi_build/console-powerpc-eabi-cube/bin/BlamGX.dol
```

The console finds the host by a UDP broadcast on port 27791. Where broadcasts
don't get through, name the host in `sd:/netboot.txt` as `address:port`, or
build it in with `-DGC_NETBOOT_HOST=address:port`. The file is read again for
every transfer, so rebuild and reset the console to run the new build.

The program's own files (maps, `gateway.txt`) still come from its disc or SD
card folder. The DOL has to load below the top 12 MiB of RAM, where GCNetboot
keeps it while copying.

## gccore.py

Core dumps of a program that takes gdb on a USB Gecko, as BlamGX does:

```sh
tools/gamecube/gccore.py dump HOST:PORT blamgx.core
powerpc-eabi-gdb BlamGX.elf -ex 'set architecture powerpc:750' \
    -ex 'target remote | tools/gamecube/gccore.py serve blamgx.core'
```

`dump` stops the program, saves the registers of all its threads and the 24
MiB of main memory, and lets it go on; that takes about 2 min 20 s. ARAM is
not in it. The file is an ELF core as Linux writes them on PowerPC, but gdb
for `powerpc-eabi` can't open those itself: `serve` plays it back.

For a crash, gdb has to be attached before it happens. Then type `disconnect`
there, which leaves the program stopped, and dump it; with `--stay` it is
still stopped after, for gdb to connect again.

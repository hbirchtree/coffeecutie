# GameCube test rig tools

## netboot

`GCNetboot` fetches a DOL from the host over the broadband adapter and runs
it, so a new build reaches the console without moving SD cards. Build it and
put `GCNetboot.elf.dol` where Swiss boots it from:

```sh
./cb build console:powerpc-eabi:cube:rel/GCNetboot
# multi_build/console-powerpc-eabi-cube/bin/GCNetboot.elf.dol
```

On the host, serve the DOL to run:

```sh
tools/gamecube/netboot/serve.py \
    multi_build/console-powerpc-eabi-cube/bin/BlamGX.elf.dol
```

The console finds the host by a UDP broadcast on port 27791. Where broadcasts
don't get through, name the host in `sd:/netboot.txt` as `address:port`, or
build it in with `-DGC_NETBOOT_HOST=address:port`. The file is read again for
every transfer, so rebuild and reset the console to run the new build.

The program's own files (maps, `gateway.txt`) still come from its disc or SD
card folder. The DOL has to load below the top 12 MiB of RAM, where GCNetboot
keeps it while copying.

# zz9k-blockstore

`zz9k-blockstore` makes the block stores that ARM apps open through the AAR
block storage calls (`aar_block_*`, `AAR_GROUP_BLOCK`). An emulator app keeps
its disk images in them, for example. A store is a preallocated image file
in the folder `AAR/BLOCK` at the root of the ZZ9000's SD card, and its name
is the file's name. An app can open only the stores in that folder; it never
reaches other files, the card's partitions or the HDF that `zzsd.device`
serves. The firmware owns the card, so the tool asks it to do each
operation through `zz9k.library`'s mailbox. The ZZ9000 rules for apps are in
[app-runtime.md](../../docs/app-runtime.md#images-events-files-and-services)
under "Block stores".

## Usage

```
zz9k-blockstore [LIST]
zz9k-blockstore CREATE <name> SIZE <bytes>[K|M|G]
zz9k-blockstore DELETE <name>
zz9k-blockstore PROTECT <name>
zz9k-blockstore UNPROTECT <name>
```

The template is `LIST/S,CREATE/K,SIZE/K,DELETE/K,PROTECT/K,UNPROTECT/K`; give
one action. Without one, the tool lists the stores.

`LIST` prints each store with its size, `protected` when it is read-only,
and `in use` while an app has it open for writing.

`CREATE` makes a store of `SIZE` bytes filled with zeros. `K`, `M` and `G`
mean KiB, MiB and GiB. The size must be whole 512-byte sectors
and at most 4 GiB less one sector, the FAT file size limit. The first
`CREATE` also makes the `AAR` and `AAR/BLOCK` folders. The card's second
core writes the zeros in steps of 256 KiB, so the Amiga stays responsive,
and the tool shows the progress. Between two steps `zzsd.device` and the
firmware's other users of the SD card get their turn; while a step runs,
`zzsd.device` waits for it. A large store takes a while: about as long as
copying a file of that size to the card. Ctrl-C stops the tool, not the
card, which finishes the store on its own. A file whose chain the firmware
cannot map (more than 512 separate runs of clusters) is deleted again and
reported as too fragmented; that only happens on a nearly full or badly
fragmented card.

`DELETE` removes a store. `PROTECT` sets the FAT read-only attribute and
`UNPROTECT` clears it; apps can open a protected store for reading only.
All three refuse a store that an app has open, and `DELETE` refuses a
protected one.

## Names

A store name is an 8.3 FAT name: up to eight characters, then optionally a
dot and up to three more, using letters, digits, `.`, `_` and `-`, and not
starting with a dot. Case does not matter; the card stores and lists names
in upper case. Examples: `DOS.IMG`, `C-DRIVE.HDD`, `GAMES`.

## Stores made elsewhere

A file copied into `AAR/BLOCK` on a PC is a store too, if its name follows
the rules above and its size is a whole number of 512-byte sectors (and not
zero). The firmware maps each store when an app opens it and refuses one
whose clusters are scattered over more than 512 runs. Copying the file onto
a freshly formatted card keeps it in one piece.

## Messages

| Message | Meaning |
| --- | --- |
| `no such store (or no SD card)` | The name is not a store in `AAR/BLOCK`, or the card has no FAT volume. |
| `in use` | An app has the store open, the card is still creating it, or the card's second core is not running or has no room for the operation. Try again later. |
| `the store is protected` | `DELETE` of a read-only store; `UNPROTECT` it first. |
| `a file of that name exists` | `CREATE` of a name that is taken, by a store (protected or not) or a folder. |
| `the SD card is full` | `CREATE` ran out of space; the partial file was removed. |
| `the file is too fragmented` | The new store needs more than 512 cluster runs; it was removed. |
| `this firmware has no block stores` | The firmware predates block stores. |

## Mailbox operations

The tool uses five operations of the app service, which take no claim
handle. They run on core 1, which owns the SD card until core 0 collects
the result. `zzsd.device` reads busy while it waits for the card. These
operations require a nonzero request ID. Multi-byte fields are big-endian
and names are NUL-padded to 16 bytes. Every reply except `BLOCK_LIST`'s and
`BLOCK_CREATE_STATUS`'s is an `AAR_E_*` code as a 32-bit word at 0; the
status is `OK`, `BAD_REQUEST` (`AAR_E_INVAL`), `NOT_FOUND` (`AAR_E_NOENT`),
`BUSY` (`AAR_E_BUSY`) or `IO_ERROR` for every other code. Read the word at 0
for those: `CREATE` of a taken name, for example, is `IO_ERROR` with
`AAR_E_EXIST`.

| Operation | Code | Request | Reply |
| --- | --- | --- | --- |
| `ZZ9K_OP_APP_BLOCK_LIST` | `0x0c0c` | index at 0 | total at 0, sectors at 4, `AAR_BLOCKF_*` flags at 8, sector size at 12, name at 16; `NOT_FOUND` with the total alone past the last store |
| `ZZ9K_OP_APP_BLOCK_CREATE` | `0x0c0d` | sectors at 0, name at 4 | completes once the file is open; the zeros follow |
| `ZZ9K_OP_APP_BLOCK_CREATE_STATUS` | `0x0c0e` | none | state at 0 (0 none since boot, 1 running, 2 finished), sectors written at 4, sectors in total at 8, result at 12, name at 16 |
| `ZZ9K_OP_APP_BLOCK_DELETE` | `0x0c0f` | name at 0 | |
| `ZZ9K_OP_APP_BLOCK_PROTECT` | `0x0c10` | 1 to set or 0 to clear at 0, name at 4 | |

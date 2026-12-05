# styxsetmsize

[Русский](MSIZE.ru.md) · [Declaration](../../include/styxserver.h) · [Build-time limits](../../include/styxmsize.h)

```c
int styxsetmsize(Styxserver *server, uint ceiling);
```

Set the highest complete-message size, including the 9P header, in bytes.
Call on the server owner after `styxinit` and before accepting clients. The
allowed range is 256 through 8,388,608 bytes. The default is `MSGMAX`. The
function returns 1 on success. A null or uninitialized server, an existing
client or a ceiling outside this range returns 0 and preserves the setting.

`Rversion` selects the smaller of the client's proposal and the server
ceiling. The first version exchange fits the small initial buffers. Larger
buffers are acquired on a successful version exchange, before processing
file data. Allocation failure returns a 9P error while preserving the original
buffers and session. The usual fid reset and pending-operation retirement
occur on a successful negotiation.

For example, after initialization call `styxsetmsize(&server, 8388608U)` before
the first `styxprocess`. A peer proposing 500 bytes on that listener gets
500 bytes. Two peers allowing 8 MiB can exchange up to 8,388,584 data bytes
in one read or write using the usual reserved header size. Each file may
supply a smaller I/O limit and a read may return fewer bytes.

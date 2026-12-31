# Connecting to a Server

By default a Tempo client connects to a Tempo server — an Unreal Editor or packaged binary using
Tempo — on the same machine (`localhost`), at port **10001**. On Linux and macOS it can use a
[Unix domain socket](#several-sims-on-one-machine-without-ports) instead, which is the easier way
to run several sims at once.

## A different machine

The client and server need not be on the same machine.

=== "Python"

    ```python
    import tempo_sim
    tempo_sim.set_server(address="my_server_ip")

    # Or in an async context, including Jupyter notebooks:
    await tempo_sim.set_server(address="my_server_ip")
    ```

=== "Rust"

    ```rust
    use tempo_sim::{set_server, set_server_async};

    set_server("my_server_ip", 10001);
    set_server_async("my_server_ip", 10001).await;
    ```

=== "C++"

    ```cpp
    #include <tempo.h>

    tempo::set_server("my_server_ip", 10001);
    ```

## A different port

You can run several Tempo servers on one machine by giving each a non-default port — via
`Project Settings → Plugins → Tempo Core → Server → Server Port`, or on the command line:

```bash
$UNREAL_ENGINE_PATH/Engine/Binaries/<PLATFORM>/UnrealEditor -ServerPort=10002
```

```bash
MyGame.sh   # or .exe / .app
MyGame.sh -ServerPort=10002
```

The command-line value takes precedence over project settings, until project settings are modified
during an Editor session.

Point the client at it:

```python
import tempo_sim
tempo_sim.set_server(port=10002)

# Or in an async context:
await tempo_sim.set_server(port=10002)
```

## Several sims on one machine, without ports

On Linux and macOS the server can listen on a **Unix domain socket** instead of a TCP port. The
socket is a file, so each sim gets a *name* rather than a number — no hunting for a free port, and
no risk of colliding with an unrelated service. The transports are exclusive: a server listens on
one or the other, never both, and a socket is reachable only from the same machine.

Start the sim on a socket via `Project Settings → Plugins → Tempo Core → Server → Server
Transport`, or on the command line:

```bash
MyGame.sh -ServerSocket=sim-a.sock
MyGame.sh -ServerSocket=/run/my-fleet/sim-a.sock   # or give it a full path
```

`-ServerSocket=` selects the socket transport, the same way `-ServerPort=` selects TCP. The log
confirms the endpoint:

```text
LogTempoCore: Display: Tempo gRPC server listening on unix:/run/user/1000/tempo/sim-a.sock
```

Point the client at the same name:

=== "Python"

    ```python
    import tempo_sim
    tempo_sim.set_socket("sim-a.sock")

    # Or in an async context, including Jupyter notebooks:
    await tempo_sim.set_socket("sim-a.sock")
    ```

=== "Rust"

    ```rust
    use tempo_sim::{set_socket, set_socket_async};

    set_socket("sim-a.sock");
    set_socket_async("sim-a.sock").await;
    ```

=== "C++"

    ```cpp
    #include <tempo.h>

    tempo::set_socket("sim-a.sock");
    ```

### How a socket name is resolved

A **bare name** like `sim-a.sock` lands in a short, user-private directory —
`$XDG_RUNTIME_DIR/tempo` on Linux, `/tmp/tempo-<uid>` on macOS. Server and clients apply the same
rule, so the name alone is enough to meet. Anything that looks like a path is used as a path, and an
empty value means `tempo.sock` in that same directory — the counterpart of the default port.

The per-user directory matters for two reasons: a socket's own permissions come from the process
umask, so access control lives on the directory (Tempo creates it `0700`), and a socket **address**
cannot hold a path longer than about 104 bytes, which a project's `Saved` directory can easily
exceed.

On Linux that directory depends on `$XDG_RUNTIME_DIR`, so a sim and a client launched from
different environments — a desktop session versus a service or container — can read the same bare
name as two different files. The server logs the path it actually bound; if a bare name doesn't
connect, compare that line with where the client is looking, or give both sides a full path.

### One variable for both sides

A client reads its endpoint from the environment at startup, so a launcher can point a sim and its
client at the same socket without either of them changing code:

```bash
export TEMPO_SERVER_SOCKET=run-7.sock
MyGame.sh -ServerSocket="$TEMPO_SERVER_SOCKET" &
python my_client.py          # already connects to run-7.sock
```

`TEMPO_SERVER_SOCKET` takes precedence over `TEMPO_SERVER_ADDRESS` and `TEMPO_SERVER_PORT`, which
work the same way for the TCP transport. An explicit `set_socket()` or `set_server()` call always
overrides the environment.

!!! warning "Sockets do not cross machines or containers"

    A Unix domain socket only reaches processes that can see the file. A client in a container needs
    the socket's directory bind-mounted (and a matching uid); a client on another machine needs TCP.
    Windows has no support for this transport in Tempo's gRPC build — use a port there.

## Shared memory, for large sensor data { #shared-memory }

When the client and the sim are on the same machine, the generated Python, Rust and C++ clients
receive large sensor payloads (images, depth, labels, dense lidar scans) through **shared memory**
instead of the gRPC connection. **It is on by default** and needs no code: the stream functions, their
messages and their order are the same either way. It works on Linux, macOS and Windows, over a port or
a Unix domain socket.

A stream uses it when all of these hold, and otherwise carries its payloads over gRPC:

- the client connects over loopback (`localhost`) or a Unix domain socket;
- the client can open the sim's shared memory: same user, and [not isolated in a container](#shared-memory-containers);
- the message has a `bytes` field of at least 64 KiB. Smaller fields always go over gRPC;
- the call goes through a generated wrapper (`stream_color_images`, ...), not a raw gRPC stub.

The first message or so of every stream goes over gRPC, while the client attaches. So do the first ones
after a stream's messages grow, when a camera's resolution is raised say, while it attaches to a larger
buffer.

### When it matters

It removes most of the cost of *moving* data, not of rendering it, so it helps when transport is a
real share of each frame:

| Your setup | Expect |
|---|---|
| Large images or dense lidar, a fast GPU, a client on the same machine | Shorter frames, most visibly when the client waits for every sensor before it steps |
| A sim limited by rendering | Little or no change in sim speed |
| Small payloads: H.264 video, bounding boxes, a default lidar's segments | No change; they are under the threshold |
| A client on another machine | No change; it can't be used. Consider [compression](#compression) or [H.264 video](../plugins/tempo-sensors.md#stream-h264-video) |

There is usually no reason to turn it off. Do so to rule it out while debugging, to compare
performance, or where memory is too tight for it.

### Turning it off

=== "One client"

    ```bash
    TEMPO_SHARED_MEMORY=0 python my_client.py    # the same variable for Rust and C++ clients
    ```

=== "The whole sim"

    ```ini
    ; Config/DefaultEngine.ini
    [SystemSettings]
    Tempo.SharedMemory=0
    ```

Both apply to streams opened afterwards. The
[settings reference](../reference/settings.md#shared-memory) lists the server's other variables.

### How much memory it uses

Each stream has its own buffer of three messages, so two clients streaming one camera use twice as
much. At 1920x1080:

| Stream | Per stream |
|---|---|
| Color | 19 MB |
| Depth | 25 MB |
| Labels | 6 MB |

Eight such cameras streaming all three need about 400 MB. When the memory can't be had, the sim logs
a warning and the messages that needed it go over gRPC:

```text
LogTempoCore: Warning: Could not size a 24.9 MB shared-memory segment (is /dev/shm full?). Messages that need it go inline.
```

A client that falls three messages behind gets further ones over gRPC until it catches up. The sim
never waits for it.

The memory is freed when the stream ends. A sim that is killed just as a stream starts can leave a buffer
behind on Linux and macOS. The next sim you run removes it when it first uses shared memory.

### Containers { #shared-memory-containers }

On Linux, a container has its own `/dev/shm` and its own network, and shared memory needs both to be
shared with the sim, along with a matching uid:

```bash
# The sim on the host, the client in a container
docker run --network=host --ipc=host --user "$(id -u)" my-client

# Each in a container of its own
docker run --name sim --ipc=shareable --shm-size=1g my-sim
docker run --network=container:sim --ipc=container:sim my-client
```

- **`/dev/shm` is 64 MB in a container by default**, about one 1080p camera with color, depth and
  labels. Raise it with `--shm-size` on the container that owns it.
- A bind-mounted [Unix domain socket](#several-sims-on-one-machine-without-ports) can stand in for the
  shared network, but not for the shared `/dev/shm`.
- Without the shared network, the client doesn't look local and shared memory is never offered. With
  it but without the shared `/dev/shm`, the client warns once and carries on over gRPC:

    ```text
    Tempo shared memory is unavailable (could not open shared-memory segment ...); payloads arrive inline.
    ```

    That process doesn't ask that sim (that address) again, so restart the client after fixing the cause.
    Other sims are unaffected.

### Checking that it is in use

The sim logs a line for each stream that uses it, once the client has attached:

```text
LogTempoCore: A client on this machine is receiving TempoSensors.ColorImage messages through shared memory (18.7 MB).
```

No such line for a stream means that its messages all go over gRPC: go through the conditions at the top
of this section.

For how much goes through it, the sim's write stats keep count:

```python
import tempo_sim.tempo_core as tc

tc.set_console_variable(name="Tempo.WriteStats", value="1")
# ... stream for a while ...
print(tc.exec_console_command(command="Tempo.WriteStats.Dump").output)
tc.set_console_variable(name="Tempo.WriteStats", value="0")
```

`shm_messages` is the number of messages sent through shared memory. `shm_fallbacks` is the number
that went over gRPC because the client was behind.

## Request timeout

By default a call waits as long as the server takes. A process that must not hang on a wedged sim
can give every call a deadline, after which it fails with `DEADLINE_EXCEEDED` (and the server is
told, through `grpc-timeout`). The setting is process-wide, like the connection, and can be
overridden for a stretch of calls -- longer for one known to be slow, such as a level load.

Only unary calls get a deadline. A gRPC deadline bounds a whole call, and a stream (camera frames,
lidar scans, state updates) is meant to outlive any one request, so streams never get one. A call's
deadline also covers connecting, when it is the call that opens the connection.

A call that fails with `DEADLINE_EXCEEDED` may still complete on the server. Before retrying one
that changes the world (spawning an actor, stepping, loading a level, calling a function), check
whether it took effect, or it may happen twice.

The C++ client has no request timeout yet.

=== "Python"

    ```python
    import tempo_sim
    import tempo_sim.tempo_core as tc

    tempo_sim.set_request_timeout(120.0)        # seconds; None for no deadline

    with tempo_sim.with_request_timeout(600.0):  # this block only, sync or async calls
        tc.load_level("/Game/Maps/Big")
    ```

    A task started inside the block keeps the override for its whole life, because asyncio copies
    the context into it.

=== "Rust"

    ```rust
    use std::time::Duration;
    use tempo_sim::{set_request_timeout, with_request_timeout, with_request_timeout_sync};

    set_request_timeout(Some(Duration::from_secs(120)));

    // Async calls inside the future, or blocking calls inside the closure.
    with_request_timeout(Some(Duration::from_secs(600)), async { /* ... */ }).await;
    with_request_timeout_sync(Some(Duration::from_secs(600)), || { /* ... */ });
    ```

    An override is seen by every call its future or closure makes, but not by a task it spawns.
    `request_timeout()` reads the deadline a call made here would get.

## Compression

`Server Compression Level` controls how Tempo compresses server messages. When the client is on
the same machine, **no compression is fastest**. Across a network, compression may reduce
bandwidth enough to be worth the CPU. See the
[settings reference](../reference/settings.md#tempo-core).

## Threading, in Python

!!! warning "The gRPC channel is bound to the event loop that created it"

    Calling the synchronous `tempo_sim` API from a different thread rebuilds the channel and kills
    any async streams already running on it.

    If you need to issue calls from another thread while a stream is active, marshal them onto the
    loop that owns the channel — `asyncio.run_coroutine_threadsafe(...)` — rather than calling the
    sync API directly.

## Notebooks

The Tempo Python API works in IPython and Jupyter. All code in a Jupyter notebook runs in an
`async` context, so you must always use the **asynchronous** form there:

```python
import tempo_sim
import tempo_sim.tempo_world as tw

await tempo_sim.set_server(address="localhost")
await tw.spawn_actor(actor_type="BP_SensorRig")
```

TempoSample ships a notebook at `Content/Python/ExampleClients/TempoSimExamples.ipynb`:

```bash
source ./TempoEnv/bin/activate
pip install jupyter
jupyter lab
```

## Verifying a connection

```python
import tempo_sim.tempo_core as tc
print(tc.get_current_level_name())
```

If that raises, check that the sim is running and that its log contains:

```text
LogTempoCore: Display: Tempo gRPC server listening on 0.0.0.0:10001
```

More failure modes in [Troubleshooting](../guides/troubleshooting.md).

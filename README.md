# Fairyland Online – Linux / Proton fix

Makes **Fairyland Online (Beta)** on Steam start and run on Linux and Steam Deck through Proton.

Without it, the game crashes on startup under every Proton version (GE-Proton, Proton Experimental, DXVK or WineD3D). The crash dialog appears a few seconds after launch, right after Steam login.

> Unofficial community fix, not affiliated with the developers. It changes nothing in the game files, nothing to do with gameplay, and nothing on the network. It only replaces a few image effects that Wine can't draw.

## Install

1. Download **`dinput.dll`** from the [latest release](../../releases/latest).
2. In Steam, right-click **Fairyland Online** → **Manage** → **Browse local files**, and put `dinput.dll` in that folder, next to `fairyland_i18n_beta.exe`.
3. Right-click the game → **Properties** → **General** → **Launch Options**, and paste:
   ```
   WINEDLLOVERRIDES="dinput=n,b" %command%
   ```
4. Under **Compatibility**, force a Proton version. Tested with **GE-Proton 11-7**; other recent Proton versions should also work.
5. Launch the game.

**Steam Deck:** do steps 1–2 in Desktop Mode (Dolphin file manager). Steps 3–5 work in either mode.

### Did it work?

The fix writes `fairyfix.log` next to the game exe. A working launch shows lines like:

```
patched 5 CreateEffect call sites
gpu: initialised (feature level 0xb000)
stats: gpu passes 71043, ...
```

### Uninstall

Delete `dinput.dll` (and `fairyfix.log`) from the game folder and clear the launch option.

## Troubleshooting

| Log says | Meaning |
|---|---|
| no `fairyfix.log` at all | The DLL isn't being loaded: check the launch option is exactly as above and the file is named `dinput.dll`. |
| `no CreateEffect call sites found` | A game update changed the code in a way the fix doesn't recognise. Please open an issue. |
| `gpu path failed ... using CPU path` | The GPU path couldn't start; the game runs but very slowly. Please open an issue with the log. |

If anything looks visually wrong (solid-coloured boxes behind sprites, wrong colours), please open an issue with a screenshot and the log. Starting the game with `FAIRYFIX_VERBOSE=1 WINEDLLOVERRIDES="dinput=n,b" %command%` gives a more detailed log.

## Why the game crashes

The game draws parts of its 2D graphics through **Direct2D built-in effects**: ChromaKey, ColorMatrix, Tint, Composite and Premultiply. Wine's Direct2D (`d2d1`):

- does not implement **ChromaKey** or **Tint**, so `ID2D1DeviceContext::CreateEffect` fails, and
- cannot draw the output of *any* effect with `DrawImage()` (Wine logs `Unhandled image`).

The game doesn't check whether `CreateEffect` failed, so the first chroma-keyed draw uses a null effect and crashes (access violation in `fairyland_i18n_beta.exe`).

## How the fix works

`dinput.dll` is a small proxy DLL. The game imports `DirectInputCreateA` from `dinput.dll`, so the `WINEDLLOVERRIDES` launch option makes Wine load this file from the game folder; it passes every DirectInput call to Wine's real `dinput.dll`.

1. On load, it scans the game exe for `CreateEffect` calls that ask for one of the five effects (matched by the effect's CLSID, not by fixed addresses, so it survives most game updates). In memory only, it redirects those calls to itself.
2. It returns its own stand-in effect objects that store the inputs and properties the game sets.
3. When Wine's `DrawImage()` asks the effect output for an `ID2D1Bitmap`, the fix renders the effect with a small D3D11 pixel shader on the game's own GPU device. The result is an ordinary Direct2D bitmap, which Wine can draw.

The game's D3D11 state is saved and restored around each pass (`SwapDeviceContextState`), the same way Wine's Direct2D does it.

## Building from source

Needs the MinGW-w64 cross compiler (`mingw-w64-gcc` on Arch, `g++-mingw-w64-i686` on Debian/Ubuntu):

```sh
./build.sh        # produces dinput.dll (32-bit, statically linked)
```

## License

MIT, see [LICENSE](LICENSE).

# OVMS build + flash web UI

A tiny Docker-based "Build & Flash" page for the OVMS V3 firmware. Build runs
inside the `ovms-buildflash` image (Espressif's IDF 3.3 image with the IDF replaced
by OVMS's own fork `openvehicles/esp-idf`, see the Dockerfile); flashing is done from the browser via
[ESP Web Tools](https://esphome.github.io/esp-web-tools/) (Chrome/Edge over
HTTPS or localhost).

## Quick start

```bash
# 1) (one time, or after changing the Dockerfile) clean rebuild of the firmware
./tools/buildflash/rebuild.sh

# 2) start the web UI (serves the page + the freshly built bins)
docker build -t ovms-buildflash tools/buildflash
docker run --rm -it -p 8000:8000 -v "$PWD":/project ovms-buildflash
# on the build server add: -e BUILDFLASH_GIT_PULL=1 [-e BUILDFLASH_BRANCH=main]
# open http://localhost:8000
```

Plug the OVMS module into **this** computer's USB before flashing.

## Two flash modes — pick the right one

| Button | Mechanism | Writes | Config (WiFi/modem/server/vehicle-id) |
|---|---|---|---|
| 🔄 **Opdatér firmware** (recommended) | **esptool-js directly** (`eraseAll:false`) | only the app `ovms3.bin` @ `0x10000` | **kept** |
| ⚡ **Full flash** (first install only) | ESP Web Tools (`/manifest.json`) | bootloader + partition table + app | **wiped** |

Use **Opdatér firmware** for normal updates. It writes only the app partition
and never touches the partition table, `nvs`, or the `/store` config filesystem,
so all settings survive. There is **no "Erase device" dialog** on this path — it
calls esptool-js' `writeFlash({ eraseAll: false })` from a small module script in
[`web/index.html`](web/index.html), so a full-chip erase is simply never issued.

### ⚠️ Why we DON'T use an ESP Web Tools "app-only" manifest here

This was the long-standing bug. ESP Web Tools (`esp-web-tools@10`) does **not**
mean "don't erase" when `new_install_prompt_erase: false`. For a device that does
**not** support Improv Serial — which OVMS does not — its `install-dialog.ts`
does the exact opposite:

```js
if (this._manifest.new_install_prompt_erase) {
  this._state = "ASK_ERASE";   // true  → let the user choose
} else {
  // Default is to erase a device that does not support Improv Serial
  this._startInstall(true);    // false → FULL CHIP ERASE, no prompt
}
```

So the old `manifest-app.json` with `new_install_prompt_erase: false` **force-wiped
the whole flash** (NVS + `/store` included) on every "update" and showed
*"All data on the device will be erased."* — the opposite of the intent. The
deprecated `new_install_skip_erase` flag is ignored in v10, and there is no
non-Improv code path that gives "install without erase, no prompt". Hence the
app-only update is driven by esptool-js directly instead of by a manifest.

### Why "Full flash" wipes config

The partition table puts the config filesystem (`/store`, FAT) at a fixed
offset, and the firmware mounts it with `format_if_mount_failed = true`
(`ovms/vehicle/OVMS.V3/main/ovms_config.cpp`). A full flash rewrites the partition table; if `/store`
can't then be mounted cleanly (or the flash was erased), the firmware
**reformats** it on boot → all config is lost. The app-only update avoids this
entirely by leaving the partition table and `/store` untouched.

## Why the web UI lost its styling (and the dos2unix fix)

The OVMS web UI bundles its CSS/JS into the firmware from
`components/ovms_webserver/assets/{style.css,script.js,…}.gz`. Those `.gz` files
are committed **empty** in git and are regenerated at build time by
`components/ovms_webserver/component.mk`, whose recipe runs `dos2unix`:

```make
cat $^ > $@ && dos2unix $@
```

The stock `espressif/idf:release-v3.3` image has **no dos2unix**, so the recipe
failed silently and embedded **empty** bundles → an unstyled web UI. The
[Dockerfile](Dockerfile) installs `dos2unix` to fix this. After the fix you must
do a **clean** rebuild (`rebuild.sh` / `rm -rf build`) so the cached empty
bundles and `ovms3.bin` are regenerated.

⚠️ Do **not** run `git checkout` on `components/ovms_webserver/assets/` — that
restores the empty committed bundles and reintroduces the styling bug.

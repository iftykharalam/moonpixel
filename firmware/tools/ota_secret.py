# Runs before every build (see platformio.ini). Provides the OTA (over-the-air update) password.
#
# The password lives in firmware/ota_secret.txt, which is git-ignored, so it never reaches GitHub.
# If the file doesn't exist, a random password is generated and saved there the first time you
# build. It is compiled into the firmware AND passed to the uploader for `pio run -e ota -t upload`,
# so you never type it. Keep the file: without it you can only update over USB again.
import pathlib, secrets

try:
    Import("env")  # noqa: F821  (PlatformIO/SCons)
except Exception:
    env = None

root = pathlib.Path(env["PROJECT_DIR"]) if env else pathlib.Path(__file__).resolve().parent.parent  # noqa: F821
secret_file = root / "ota_secret.txt"
if not secret_file.exists():
    secret_file.write_text(secrets.token_urlsafe(18) + "\n")
    print(f"[ota] generated a new OTA password in {secret_file.name} (git-ignored)")
password = secret_file.read_text().strip()

# Listed twice in platformio.ini: as "pre:" (compile the password in) and as "post:" (hand it to
# the OTA uploader - PlatformIO resets the uploader's options in between, so it has to come last).
if env is not None:
    if str(env.get("UPLOADER", "")).endswith("espota.py"):                  # noqa: F821  post: OTA upload
        env.Append(UPLOADERFLAGS=["--auth=" + password])                   # noqa: F821
    elif "OTA_PASSWORD" not in str(env.get("CPPDEFINES", "")):             # noqa: F821  pre: compile in
        env.Append(CPPDEFINES=[("OTA_PASSWORD", env.StringifyMacro(password))])  # noqa: F821

"""Install the test NodeCore in a debuggable APK and run it with its own app UID."""
import os
import re
from pathlib import Path
import selectors
import socket
import subprocess
import sys
import tarfile
import time
import uuid
import zipfile


class AndroidFixture:
    def __init__(self, serial, work):
        self.adb = ["adb", "-s", serial]
        self.work = work
        self.package = "org.dinerolabs.qualification.q" + uuid.uuid4().hex
        self.app = [*self.adb, "shell", "-T", "run-as", self.package]
        self.abi = subprocess.check_output([*self.adb, "shell", "getprop", "ro.product.cpu.abi"], text=True).strip()
        if self.abi not in ("arm64-v8a", "x86_64"):
            raise ValueError("unsupported Android emulator ABI: " + self.abi)
        sdk = Path(os.environ["ANDROID_HOME"])
        self.tools = max((p for p in (sdk / "build-tools").iterdir() if (p / "aapt2").exists() and
                          all(v.isdigit() for v in p.name.split("."))), key=lambda p: tuple(map(int, p.name.split("."))))
        platform = max((p for p in (sdk / "platforms").glob("android-*") if p.name[8:].isdigit()),
                       key=lambda p: int(p.name[8:]))
        manifest = work / "AndroidManifest.xml"
        manifest.write_text(f'''<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="{self.package}">
  <uses-permission android:name="android.permission.INTERNET"/>
  <application android:debuggable="true" android:extractNativeLibs="true"/>
  <instrumentation android:name="org.dinerolabs.qualification.DriverInstrumentation" android:targetPackage="{self.package}"/>
</manifest>''')
        self.base = work / "manifest.apk"
        subprocess.run([self.tools / "aapt2", "link", "-I", platform / "android.jar", "--manifest", manifest,
                        "--min-sdk-version", "28", "--target-sdk-version", "35", "-o", self.base], check=True)
        classes, dex = work / "classes", work / "dex"
        classes.mkdir()
        dex.mkdir()
        subprocess.run(["javac", "--release", "8", "-classpath", platform / "android.jar", "-d", classes,
                        Path(__file__).with_name("DriverInstrumentation.java")], check=True)
        subprocess.run([self.tools / "d8", "--min-api", "28", "--lib", platform / "android.jar",
                        "--output", dex, *classes.rglob("*.class")], check=True)
        with zipfile.ZipFile(self.base, "a") as apk:
            apk.write(dex / "classes.dex", "classes.dex")
        self.keystore = work / "fixture.jks"
        subprocess.run(["keytool", "-genkeypair", "-keystore", self.keystore, "-alias", "regtest",
                        "-storepass", "regtest-only", "-keypass", "regtest-only", "-keyalg", "RSA", "-validity", "7",
                        "-dname", "CN=Local Regtest Fixture"], stdout=subprocess.DEVNULL, check=True)
        self.installed = False
        self.instrument = self.forward = None

    def install(self, artifact, chain):
        # Package manager replacement retains private app data across all three
        # builds. Android's linker loads the libraries from the installed APK.
        apk = self.work / "subject.apk"
        apk.write_bytes(self.base.read_bytes())
        with zipfile.ZipFile(apk, "a", zipfile.ZIP_DEFLATED, compresslevel=1) as archive:
            for p in (artifact / "regtest").iterdir():
                archive.write(p, f"lib/{self.abi}/{p.name}")
        aligned = self.work / "aligned.apk"
        subprocess.run([self.tools / "zipalign", "-f", "4", apk, aligned], check=True)
        subprocess.run([self.tools / "apksigner", "sign", "--ks", self.keystore,
                        "--ks-pass", "pass:regtest-only", aligned], check=True)
        subprocess.run([*self.adb, "install", "--no-incremental", "-r", "-t", aligned], check=True)
        self.installed = True
        home = subprocess.check_output([*self.app, "pwd"], text=True).strip()
        if not home.startswith("/data/") or not home.endswith("/" + self.package):
            raise ValueError("run-as did not select the expected app data directory")
        wallet = home + "/files/wallet"
        subprocess.run([*self.app, "mkdir", "-p", wallet], check=True)
        if chain:
            packed = self.work / "chain.tar"
            with tarfile.open(packed, "w") as archive:
                for part in chain.iterdir():
                    archive.add(part, arcname=part.name)
            with packed.open("rb") as stream:
                # Android 9/10 tar otherwise tries to chown every entry to the host runner.
                subprocess.run([*self.app, "tar", "--no-same-owner", "-xf", "-", "-C", wallet],
                               stdin=stream, check=True)
        self.forward = subprocess.check_output([*self.adb, "forward", "tcp:0",
                                                "localabstract:" + self.package + ".wallet"], text=True).strip()
        self.instrument = subprocess.Popen([*self.adb, "shell", "am", "instrument", "-w", self.package +
            "/org.dinerolabs.qualification.DriverInstrumentation"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return wallet, [sys.executable, str(Path(__file__).resolve()), self.forward]

    def stop(self):
        if self.forward:
            subprocess.run([*self.adb, "forward", "--remove", "tcp:" + self.forward], capture_output=True)
            self.forward = None
        if self.instrument:
            try:
                status, _ = self.instrument.communicate(timeout=30)
                if self.instrument.returncode or "INSTRUMENTATION_CODE: -1" not in status:
                    raise RuntimeError("Android instrumentation failed: " + status[-500:])
            except subprocess.TimeoutExpired:
                subprocess.run([*self.adb, "shell", "am", "force-stop", self.package], check=True)
                self.instrument.kill()
                self.instrument.wait()
                raise
            finally:
                self.instrument = None

    def diagnostics(self):
        if not self.installed:
            return []
        result = subprocess.run([*self.app, "tail", "-n", "300", "files/driver.log"], capture_output=True,
                                text=True, errors="replace", timeout=15)
        return result.stdout.splitlines()

    def native_failure(self):
        # Keep only this fixture's Java loader error, fatal signal and first frames.
        # The device log and the wallet directory can contain unrelated private data.
        def logcat(*filters):
            return subprocess.run([*self.adb, "logcat", "-d", "-v", "raw", *filters],
                                  capture_output=True, text=True, errors="replace", timeout=15).stdout.splitlines()
        details = [line[:400] for line in logcat("-s", "DineroQualification:E") if line.startswith(self.package + ":")]
        ours = False
        for line in logcat("-b", "crash"):
            if ">>> " in line:
                ours = f">>> {self.package} <<<" in line
            if ours and re.match(r"\s*(?:signal \d+ \(SIG|#0[0-4] pc )", line):
                details.append(line.strip()[:400])
        return details[-12:]

    def activation_journal(self, wallet):
        names = subprocess.check_output([*self.app, "ls", "-a", wallet], text=True).splitlines()
        pending = ".core-reopen-pending-v1"
        completed = [n for n in names if re.fullmatch(re.escape(pending) + r"\.completed-[0-9a-f]{32}", n)]
        if len(completed) != 1 or pending in names or pending + ".partial" in names:
            raise ValueError("Android activation journal was not archived")
        marker = completed[0]
        journal = wallet + "/.core-reopen-candidates-v1-" + marker.rsplit("-", 1)[1]
        if subprocess.check_output([*self.app, "ls", "-A", journal], text=True).splitlines() != ["candidates.sealed"]:
            raise ValueError("Android activation journal was not sealed")
        sums = subprocess.check_output([*self.app, "sha256sum", wallet + "/" + marker, journal + "/candidates.sealed"],
                                       text=True).splitlines()
        api = int(subprocess.check_output([*self.adb, "shell", "getprop", "ro.build.version.sdk"], text=True))
        return dict(android_api=api, completed_sha256=sums[0].split()[0], sealed_sha256=sums[1].split()[0])

    def close(self):
        if self.installed:
            subprocess.run([*self.adb, "uninstall", self.package], check=True)


def relay(port):
    deadline = time.monotonic() + 40
    while time.monotonic() < deadline:
        try:
            link = socket.create_connection(("127.0.0.1", port), timeout=3)
        except OSError:
            time.sleep(0.25)
            continue
        try:
            with link.makefile("rb", buffering=0) as greeting:
                if greeting.readline(64) == b"DINERO-FIXTURE-1\n":
                    break
        except OSError:
            pass
        link.close()
        time.sleep(0.25)
    else:
        raise RuntimeError("Android app did not open its test socket")
    link.settimeout(None)
    # Read both descriptors in one loop. On a fast native stop, the peer can
    # close while the host still owns stdin. No reader thread should survive it.
    with link, selectors.DefaultSelector() as ready:
        ready.register(link, selectors.EVENT_READ)
        ready.register(sys.stdin, selectors.EVENT_READ)
        while True:
            for key, _ in ready.select():
                try:
                    if key.fileobj is link:
                        data = link.recv(65536)
                        if not data:
                            return
                        sys.stdout.buffer.write(data)
                        sys.stdout.buffer.flush()
                    else:
                        data = os.read(key.fd, 65536)
                        if data:
                            link.sendall(data)
                        else:
                            ready.unregister(sys.stdin)
                            link.shutdown(socket.SHUT_WR)
                except (BrokenPipeError, ConnectionResetError):
                    return

if __name__ == "__main__":
    relay(int(sys.argv[1]))

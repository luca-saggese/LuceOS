#!/usr/bin/env python3
"""Run commands in NovaOS's Terminal under QEMU and capture their output.

    tools/novarun.py [options] [--put HOSTDIR=C:\\Dir ...] COMMAND ...

Boots build/nova.img (a throwaway snapshot) with a fresh data disk holding
the --put trees, opens the Terminal (Win, "terminal", Enter), enables its
test serial capture and types each COMMAND, waiting for completion.
Prints each command's output.  A COMMAND of the form
"!shot NAME.png" saves a screenshot, "!wait N" waits N seconds and
"!keys a b ctrl-c" presses QEMU key names, "!click X Y" clicks at a
logical screen point (1280x800 at the default mode), "!wheel X Y N" turns
the wheel N notches there (+ towards the user: scrolls down), "!type TEXT" types
without waiting (\\n Enter, \\e Esc), "!done N" waits up to N seconds
for the running command to end and "!reboot" restarts NovaOS
("shutdown /r": the data disk keeps drive C:) and opens the Terminal again.

Options: --mem MiB (2048), --smp N (2), --timeout S per command (120),
--keep DIR (keep the serial log, data disk and screenshots there),
--img PATH (the boot image), --wav PATH (an Intel HD Audio card whose
output QEMU records to PATH), --rec PATH (an Intel HD Audio card whose
microphone hears the WAV at PATH over and over, through a private
PulseAudio server; with --wav its output is recorded too), --net (a network card on QEMU user
networking; the host is 10.0.2.2), --monitors N (N - 1 more monitors, QEMU
secondary-vga devices; "!shot NAME.png" then also saves NAME-2.png, ...).

Other tools (tools/selftest.py) import the Nova class to drive a boot.
"""
import argparse, json, os, re, shlex, shutil, signal, socket, subprocess, sys, tempfile, time
import codecs
import secrets

import qemu_audio

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OVMF = os.environ.get('NOVARUN_OVMF') or next((
    p for p in ('/usr/share/ovmf/OVMF.fd', '/usr/share/OVMF/OVMF_CODE.fd',
                '/usr/share/qemu/OVMF.fd',
                '/opt/homebrew/share/qemu/edk2-x86_64-code.fd',
                '/usr/local/share/qemu/edk2-x86_64-code.fd') if os.path.exists(p)), None)

SHIFTED = {'!': '1', '@': '2', '#': '3', '$': '4', '%': '5', '^': '6', '&': '7', '*': '8',
           '(': '9', ')': '0', '_': 'minus', '+': 'equal', '{': 'bracket_left',
           '}': 'bracket_right', '|': 'backslash', ':': 'semicolon', '"': 'apostrophe',
           '<': 'comma', '>': 'dot', '?': 'slash', '~': 'grave_accent'}
PLAIN = {' ': 'spc', '-': 'minus', '=': 'equal', '[': 'bracket_left', ']': 'bracket_right',
         '\\': 'backslash', ';': 'semicolon', "'": 'apostrophe', ',': 'comma', '.': 'dot',
         '/': 'slash', '`': 'grave_accent', '\n': 'ret', '\t': 'tab'}


def keys_for(ch):
    if ch.isalpha():
        return (['shift'] if ch.isupper() else []) + [ch.lower()]
    if ch.isdigit():
        return [ch]
    if ch in SHIFTED:
        return ['shift', SHIFTED[ch]]
    return [PLAIN[ch]]


class Qmp:
    def __init__(self, path):
        for _ in range(100):
            try:
                self.s = socket.socket(socket.AF_UNIX)
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.1)
        self.f = self.s.makefile('rw')
        self.f.readline()
        self.cmd('qmp_capabilities')

    def cmd(self, name, **args):
        self.f.write(json.dumps({'execute': name, 'arguments': args}) + '\n')
        self.f.flush()
        while True:
            r = json.loads(self.f.readline())
            if 'return' in r or 'error' in r:
                return r

    def key(self, *names, hold=60):
        self.cmd('send-key', keys=[{'type': 'qcode', 'data': n} for n in names], **{'hold-time': hold})

    def type(self, text):
        # Each key is held 30 ms and the next follows 50 ms after it: QEMU
        # queues a key's hold as a delay in its input queue, so keys held
        # longer than they are spaced pile up there and, past its limit
        # (about 1,000 events: some 600 characters at the old 60 ms hold
        # and 30 ms spacing), are dropped, Enter and key releases too (a
        # dropped release leaves the key held down, repeating).  A long
        # line also gets a breather every 40 keys: under emulation the
        # desktop redraws slower than keys come, and the keyboard's own
        # queue (16 events on QEMU's USB keyboard) overflows
        for i, ch in enumerate(text):
            self.key(*keys_for(ch), hold=30)
            time.sleep(0.05)
            if i % 40 == 39:
                time.sleep(1)


class Serial:
    FRAME = re.compile(r'\[UM\] terminal\.exe: NOVARUN-(READY|DATA|DONE) ([0-9a-f]{16})(?: ([0-9a-f]+))?\r?\n')
    VT_SEQUENCE = re.compile(rb'\x1b(?:\[[0-?]*[ -/]*[@-~]|[\]PX^_][^\x07\x1b]*(?:\x07|\x1b\\)'
                             rb'|[ -/]*[0-OQ-WY-Z\\\x60-\x7e])')

    def __init__(self, path):
        self.path, self.pos = path, 0
        self.watch = None                   # function(text): sees everything read (Nova's UAC answer)
        self.select_console(None)

    def select_console(self, token):
        self.token = token
        self.native_ready = False
        self.completed = 0
        self.exit_code = None
        self.serial_tail = ''
        self.vt_tail = b''
        self.console_decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')

    def console_text(self, data, final=False):
        # A debug frame can end inside a control sequence or a UTF-8 scalar.
        data = self.VT_SEQUENCE.sub(b'', self.vt_tail + data)
        self.vt_tail = b''
        escape = data.find(b'\x1b')
        if escape >= 0:
            if not final and len(data) - escape <= 4096:
                self.vt_tail = data[escape:]
            data = data[:escape]
        text = self.console_decoder.decode(data.replace(b'\r', b''), final)
        if final:
            self.console_decoder.reset()
        return text

    def decode_frames(self, text):
        lines = (self.serial_tail + text).split('\n')
        self.serial_tail = lines.pop()
        output = []
        for line in lines:
            line += '\n'
            frame = self.FRAME.fullmatch(line)
            if not frame or frame[2] != self.token:
                output.append(line)
            elif frame[1] == 'READY' and frame[3] is None:
                self.native_ready = True
            elif self.native_ready and frame[1] == 'DATA' and frame[3] and len(frame[3]) % 2 == 0:
                output.append(self.console_text(bytes.fromhex(frame[3])))
            elif self.native_ready and frame[1] == 'DONE' and frame[3] and frame[3].isdigit():
                output.append(self.console_text(b'', final=True))
                self.completed += 1
                self.exit_code = int(frame[3])
        return ''.join(output)

    def read_new(self):
        try:
            with open(self.path, 'rb') as f:
                f.seek(self.pos)
                d = f.read()
        except FileNotFoundError:
            return ''
        self.pos += len(d)
        text = d.decode('latin-1')
        if self.watch and text:
            self.watch(text)
        return self.decode_frames(text) if self.token else text

    def wait(self, needle, timeout):
        return self.wait_until(lambda text: needle in text, timeout)

    def wait_until(self, predicate, timeout, buf=''):
        end = time.monotonic() + timeout
        while True:
            buf += self.read_new()
            if predicate(buf):
                return buf, True
            left = end - time.monotonic()
            if left <= 0:
                return buf, False
            time.sleep(min(0.25, left))


def put_ntfs(path, puts):
    """Copy @puts ((host path, "C:\\dir") pairs) onto the NTFS volume @path,
    mounted with ntfs-3g (FUSE; through sudo when not root, as on CI runners).
    umask 0: the descriptors ntfs-3g writes let everyone change them, as
    files the user put there themselves"""
    sudo = [] if os.geteuid() == 0 else ['sudo', '-n']
    mnt = tempfile.mkdtemp(prefix='novadata')
    subprocess.run(sudo + ['ntfs-3g', '-o', f'uid={os.getuid()},gid={os.getgid()},umask=000', path, mnt], check=True)
    try:
        for host, dest in puts:
            target = os.path.join(mnt, *[p for p in dest.replace('C:', '', 1).split('\\') if p])
            if os.path.isdir(host):
                shutil.copytree(host, target, dirs_exist_ok=True)
            else:
                os.makedirs(os.path.dirname(target), exist_ok=True)
                shutil.copyfile(host, target)
    finally:
        subprocess.run(sudo + ['umount', mnt], check=True)
        os.rmdir(mnt)


def make_data(path, puts, size_mb, fs='fat'):
    with open(path, 'wb') as f:
        f.truncate(size_mb << 20)
    if fs == 'ntfs':                # an installed system's C: (docs/design/disk-c.md): the volume is drive C: itself
        mkntfs = shutil.which('mkntfs') or '/usr/sbin/mkntfs'
        subprocess.run([mkntfs, '-F', '-Q', '-L', 'NOVADATA', '-p', '0', '-H', '255', '-S', '63', path],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if puts:
            put_ntfs(path, puts)
        return
    subprocess.run(['mkfs.fat', '-F32', '-n', 'NOVADATA', path], check=True, stdout=subprocess.DEVNULL)
    env = dict(os.environ, MTOOLS_SKIP_CHECK='1')
    subprocess.run(['mmd', '-i', path, '::/NOVA', '::/NOVA/C'], check=True, env=env)
    made = set()
    for host, dest in puts:
        parts = [p for p in dest.replace('C:', '', 1).strip('\\').split('\\') if p]
        for i in range(1, len(parts) + 1):
            d = '::/NOVA/C/' + '/'.join(parts[:i])
            if d not in made and (i < len(parts) or os.path.isdir(host)):
                subprocess.run(['mmd', '-i', path, d], env=env, stderr=subprocess.DEVNULL)
                made.add(d)
        target = '::/NOVA/C/' + '/'.join(parts)
        if os.path.isdir(host):
            for e in sorted(os.listdir(host)):
                subprocess.run(['mcopy', '-s', '-o', '-i', path, os.path.join(host, e), target + '/'],
                               check=True, env=env)
        else:
            subprocess.run(['mcopy', '-o', '-i', path, host, target], check=True, env=env)


def qemu_binary():
    """The QEMU to run: NOVARUN_QEMU, or qemu-system-x86_64 from PATH"""
    return os.environ.get('NOVARUN_QEMU', 'qemu-system-x86_64')


def has_capture_audio():
    return bool(shutil.which('pulseaudio')) or qemu_audio.available(qemu_binary())


def display_args(args):
    """QEMU's -display: none, but a GPU with 3D (virtio-vga-gl, virtio-gpu-gl-pci)
    needs an OpenGL display; on a host without a screen that is SDL on Xvfb
    (DISPLAY set; NOVARUN_GL_DISPLAY overrides)"""
    if any(re.match(r'virtio-(?:vga|gpu)-gl', a) for a in args):
        return ['-display', os.environ.get('NOVARUN_GL_DISPLAY', 'sdl,gl=on')]
    return ['-display', 'none']


def accel_args():
    """KVM when /dev/kvm is usable, TCG otherwise.  NOVARUN_ACCEL=tcg|kvm forces one."""
    want = os.environ.get('NOVARUN_ACCEL', 'auto')
    if want == 'auto':
        want = 'kvm' if os.access('/dev/kvm', os.R_OK | os.W_OK) else 'tcg'
    return ['-accel', want]


class Nova:
    """One NovaOS boot in QEMU, with a serial-mirrored Terminal by default."""

    def __init__(self, img=None, work=None, puts=(), mem=2048, smp=2, data_mb=1024, wav=None,
                 extra_args=(), boot_timeout=300, net=False, keep_data=False, vga=('-vga', 'std'), rec=None, serial_path=None,
                 cpu_flags='', data_fs='fat', open_terminal=True):
        if not OVMF:
            raise RuntimeError('UEFI firmware was not found. Set NOVARUN_OVMF to the x86-64 firmware image.')
        # cpu_flags: more CPU features for this boot (",+monitor": tests/selftest/devices/laptop's C-states)
        self.work = work or tempfile.mkdtemp(prefix='novarun')
        # more monitors: QEMU display devices with an id (-device secondary-vga,id=head2), and
        # each further output of a virtio GPU with an id (-device virtio-vga,max_outputs=3,id=gpu)
        self.heads = [(m.group(1), 0) for a in extra_args
                      for m in [re.match(r'(?:secondary-vga|bochs-display),(?:.*,)?id=([\w-]+)', a)] if m]
        for a in extra_args:
            m, n = re.match(r'virtio-(?:vga|gpu-pci),(?:.*,)?id=([\w-]+)', a), re.search(r'max_outputs=(\d+)', a)
            if m and n:
                self.heads += [(m.group(1), h) for h in range(1, int(n.group(1)))]
        os.makedirs(self.work, exist_ok=True)
        data, self.serial_path, sock, mon = (os.path.join(self.work, n)
                                             for n in ('data.img', 'serial.log', 'qmp.sock', 'monitor.sock'))
        # A caller can retain live serial evidence outside the temporary VM
        # directory, including when a workflow timeout interrupts Python.
        if serial_path:
            self.serial_path = os.path.abspath(serial_path)
            os.makedirs(os.path.dirname(self.serial_path), exist_ok=True)
        for p in (self.serial_path, sock, mon):
            if os.path.exists(p):
                os.unlink(p)
        if not (keep_data and os.path.exists(data)):     # keep_data: the drive C: an earlier boot saved
            make_data(data, puts, data_mb, data_fs)
        self.wav = wav
        self.rec = rec
        self.extra = list(extra_args)
        self.qmp = None
        self.open_terminal = open_terminal
        self.wedged = False                 # set by run(): a program hung and the machine did not answer the keys
        self.stuck = False                  # set by run(): a program hung and Ctrl+C did not bring the Terminal back
        self.command_exit_code = None       # actual cmd status with the native Terminal
        self._command_count = 0
        self.dbus_audio = None
        env = None
        if rec and qemu_audio.available(qemu_binary()):
            self.dbus_audio = qemu_audio.DbusAudio(self.work, rec, wav)
            audio, env = self.dbus_audio.args(), self.dbus_audio.env
        elif rec:
            audio, env = self.pulse_input(rec)
        elif wav:
            audio = ['-audiodev', f'wav,id=snd0,path={os.path.abspath(wav)},out.frequency=48000',
                     '-device', 'intel-hda', '-device', 'hda-output,audiodev=snd0']
        else:
            audio = []
        self.launched = time.time()
        qemu_args = ([qemu_binary(), '-machine', 'q35'] + accel_args() + ['-cpu', 'qemu64,+rdtscp,+ssse3,+sse4.1,+sse4.2,+popcnt,+xsave,+xsaveopt,+avx,+f16c,+smep,+smap' + cpu_flags,
                                   '-m', str(mem), '-smp', str(smp),
                                   '-drive', f'if=pflash,format=raw,readonly=on,file={OVMF}',
                                   *([] if img is False else      # img=False: no boot disk (the boot device is in extra_args)
                                     ['-drive', f'format=raw,file={img or os.path.join(ROOT, "build", "nova.img")},snapshot=on']),
                                   '-drive', f'format=raw,file={data}',
                                   '-serial', f'file:{self.serial_path}'] + list(vga) + display_args(list(vga) + list(extra_args)) + [
                                   '-nic', 'user,model=e1000e' if net else 'none',
                                   '-qmp', f'unix:{sock},server,nowait',
                                   '-monitor', f'unix:{mon},server,nowait'] +      # (tools/ci/host_watch.py asks it about a hang)
                                  audio +
                                  (['-s'] if os.environ.get('NOVARUN_GDB') else []) +   # gdb server on :1234
                                  list(extra_args))
        try:
            self.q = subprocess.Popen(qemu_args, env=env)
        except OSError:
            self.stop_pulse()
            if self.dbus_audio:
                self.dbus_audio.close()
            raise
        # UAC's consent prompt (kernel/wm/consent.c): a program asking to run
        # as administrator is let, as the person at the keyboard would
        # (Alt+Y), unless a test answers it itself (uac_auto False)
        self.uac_auto = True
        self._uac_tail = ''
        try:
            if self.dbus_audio:
                self.dbus_audio.start()
            self.sr = Serial(self.serial_path)
            self.sr.watch = self._uac_watch
            self.sock = sock
            self.start(boot_timeout)
        except BaseException:
            self.close()
            raise

    def start(self, boot_timeout=300):
        """Wait for the desktop, then open the Terminal mirrored to serial"""
        self.sr.select_console(None)
        marker = 'Entering kernel main loop'
        out, _ = self.sr.wait_until(lambda text: marker in text or self.q.poll() is not None, boot_timeout)
        self.booted = time.time()           # (the desktop is up: tools/ci/perf.py times the boot to here)
        if marker not in out:
            if self.q.poll() is not None:
                raise RuntimeError(f'QEMU exited during boot with status {self.q.returncode}:\n' + out[-3000:])
            raise RuntimeError('NovaOS did not boot:\n' + out[-3000:])
        usb_ready = '[KBDHID] 0627:0001: keyboard'
        if any(a.startswith('usb-kbd') for a in self.extra) and usb_ready not in out:
            # (QEMU types on its newest keyboard, the USB one: the keys go
            # nowhere until the keyboard class driver runs it, kernel/nt/kbdhid.c)
            more, _ = self.sr.wait(usb_ready, 60)
            out += more
        self.boot_log = out
        if not self.qmp:
            self.qmp = Qmp(self.sock)
        if not self.open_terminal:
            return
        time.sleep(2)
        self.open_mirrored_terminal()

    def open_mirrored_terminal(self):
        """Launch a Terminal window from Start and enable its output capture."""
        self.qmp.key('meta_l')
        time.sleep(1)
        self.qmp.type('terminal\n')
        time.sleep(3)

        return self.enable_terminal_capture()

    def enable_terminal_capture(self):
        """Negotiate the serial transport of the currently focused Terminal."""
        out = self.sr.read_new()
        self.sr.select_console(secrets.token_hex(8))
        self.qmp.type(f'serial on {self.sr.token}\n')
        more, ok = self.sr.wait_until(lambda _: self.sr.native_ready, 8)
        out += more
        if not ok:
            self.sr.select_console(None)
            self.qmp.type('serial on\n')
            more, ok = self.sr.wait('[TERM-DONE]', 30)
            out += more
        self.begin_command()
        if not ok:
            raise RuntimeError('Terminal did not enable serial capture:\n' + out[-3000:])
        return out.replace('\n[TERM-DONE]\n', '\n')

    def begin_command(self):
        self.sr.read_new()
        self._command_count = self.sr.completed
        self.command_exit_code = None

    def command_finished(self, text):
        if self.sr.native_ready:
            return self.sr.completed > self._command_count
        return '[TERM-DONE]' in text

    def wait_command(self, timeout, text=''):
        text, ok = self.sr.wait_until(self.command_finished, timeout, text)
        if ok and self.sr.native_ready:
            self.command_exit_code = self.sr.exit_code
            self._command_count = self.sr.completed
        return text, ok

    def _uac_watch(self, text):
        old = self._uac_tail
        seen = old + text
        self._uac_tail = seen[-300:]
        if not self.uac_auto or not self.qmp:
            return
        for m in re.finditer(r'\[UAC\] Consent prompt for [^\n]*\n', seen):
            if m.end() > len(old):            # (a line not answered already: it ends in the new text)
                time.sleep(0.5)
                self.qmp.key('alt', 'y')

    def reboot(self, boot_timeout=300):
        """Restart NovaOS (shutdown /r) and open the Terminal again; the
        boot's log (up to the desktop) is returned"""
        self.sr.read_new()
        self.qmp.type('shutdown /r\n')
        self.start(boot_timeout)
        return self.boot_log

    def run(self, cmd, timeout=120, shot=None, acts=()):
        """Type @cmd into the Terminal; returns (serial output, finished in time).
        @shot = (regex, path): a screenshot 2 s after the output matches
        regex (while the program is still drawing).  @acts: (regex, function)
        pairs; each function is called with this Nova once the output
        matches its regex (a program asking the test to do something)"""
        self.begin_command()
        self.qmp.type(cmd + '\n')
        got, ok, end = '', False, time.time() + timeout
        pending = list(acts)
        pat = re.compile(shot[0]) if shot else None
        while (pending or pat) and time.time() < end and not self.command_finished(got):
            time.sleep(0.25)
            got += self.sr.read_new()
            if pat and pat.search(got) and not self.command_finished(got):
                time.sleep(2)
                self.shot(shot[1])
                pat = None
            for a in [a for a in pending if re.search(a[0], got)]:
                pending.remove(a)
                a[1](self)
        got, ok = self.wait_command(max(0, end - time.time()), got)
        if not ok:
            # Where is everything?  Ctrl+Alt+F12 makes the kernel log every
            # program's threads (a program that ignores Ctrl+C, or answers
            # it from a thread of its own, leaves no other trace of where
            # its main thread sat), then Ctrl+C stops the program
            self.qmp.key('ctrl', 'alt', 'f12')
            time.sleep(5)
            dump = self.sr.read_new()
            got += dump
            self.qmp.key('ctrl', 'c')
            more, recovered = self.wait_command(20)
            got += more
            # No dump (the desktop thread answers the key) and Ctrl+C did nothing either:
            # the machine is stuck, not the program.  Every test after this one would only
            # wait out its own limit (the graphics job burned its hour that way)
            self.stuck = not recovered
            self.wedged = self.stuck and not dump.strip()
        else:
            self.stuck = self.wedged = False
        return got.replace('\n[TERM-DONE]\n', '').rstrip(), ok

    def pulse_input(self, rec):
        """QEMU arguments for an hda-micro card on a private PulseAudio
        server: its microphone hears the null sink "novain", which paplay
        keeps playing @rec into, and its output goes to the null sink
        "novaout", whose monitor parecord saves (for --wav).  Null sinks run
        on a clock, so the guest records and plays in real time."""
        d = os.path.join(self.work, 'pulse')
        os.makedirs(d, exist_ok=True)
        sock = os.path.join(d, 'sock')
        env = dict(os.environ, PULSE_RUNTIME_PATH=d, HOME=d, PULSE_SERVER='unix:' + sock)
        self.pulse = [subprocess.Popen(
            ['pulseaudio', '-n', '--daemonize=no', '--exit-idle-time=-1', '--disallow-exit', '--use-pid-file=no',
             '-L', f'module-native-protocol-unix socket={sock} auth-anonymous=1',
             '-L', 'module-null-sink sink_name=novain rate=48000 channels=2',
             '-L', 'module-null-sink sink_name=novaout rate=48000 channels=2'],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)]
        for _ in range(100):
            if subprocess.run(['pactl', 'info'], env=env, capture_output=True).returncode == 0:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError('PulseAudio did not start (is it installed?)')
        self.pulse.append(subprocess.Popen(['sh', '-c', 'while paplay -d novain "$0"; do :; done', os.path.abspath(rec)],
                                           env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                           start_new_session=True))
        if self.wav:
            self.pulse.append(subprocess.Popen(['parecord', '-d', 'novaout.monitor', '--rate=48000', '--channels=2',
                                                '--format=s16le', '--file-format=wav', os.path.abspath(self.wav)],
                                               env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                               start_new_session=True))
        return (['-audiodev', f'pa,id=snd0,server=unix:{sock},in.name=novain.monitor,out.name=novaout,'
                 'in.frequency=48000,out.frequency=48000',
                 '-device', 'intel-hda', '-device', 'hda-micro,audiodev=snd0'], None)

    def stop_pulse(self):
        for p in reversed(getattr(self, 'pulse', [])):     # parecord first: SIGINT finishes its WAV
            try:
                os.killpg(p.pid, signal.SIGINT)
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
                p.wait()
            except ProcessLookupError:
                pass
        self.pulse = []

    def shot(self, path):
        """A screenshot of the primary display at @path; with more monitors,
        each further one's at PATH-2.png, PATH-3.png, ... (an output with no
        monitor on it has none)"""
        def capture(path, **head):
            r = self.qmp.cmd('screendump', filename=os.path.abspath(path), format='png', **head)
            if 'error' not in r or sys.platform != 'darwin' or not shutil.which('sips'):
                return r
            # Some macOS QEMU distributions only support raw PPM screenshots.
            with tempfile.TemporaryDirectory(prefix='novarun-shot') as tmp:
                ppm = os.path.join(tmp, 'frame.ppm')
                fallback = self.qmp.cmd('screendump', filename=ppm, **head)
                if 'error' in fallback:
                    return r
                subprocess.run(['sips', '-s', 'format', 'png', ppm, '--out', os.path.abspath(path)],
                               check=True, stdout=subprocess.DEVNULL)
                return fallback

        r = capture(path)
        if 'error' in r:
            raise RuntimeError(f"screendump: {r['error'].get('desc', r['error'])}")
        for i, (dev, head) in enumerate(self.heads):
            name = re.sub(r'(\.png)?$', f'-{i + 2}.png', path, count=1)
            capture(name, device=dev, **({'head': head} if head else {}))

    def hmp(self, line):
        """A QEMU monitor command (e.g. "o /b 0xe8 1": write an I/O port)"""
        return self.qmp.cmd('human-monitor-command', **{'command-line': line}).get('return', '')

    def status(self):
        return self.qmp.cmd('query-status').get('return', {}).get('status')

    def move_to(self, x, y):
        """Move the mouse to logical screen point (x, y): HMP relative moves from the top-left
        corner, 40 pixels at a time (QMP input-send-event moves do nothing on this mouse)"""
        hmp = lambda c: self.qmp.cmd('human-monitor-command', **{'command-line': c})
        for _ in range(40):
            hmp('mouse_move -100 -100')
            time.sleep(0.01)
        while x > 0 or y > 0:
            dx, dy = min(x, 40), min(y, 40)
            hmp(f'mouse_move {dx} {dy}')
            time.sleep(0.02)
            x -= dx
            y -= dy
        time.sleep(0.3)

    def click(self, x, y, button=1):
        """Click at logical screen point (x, y)"""
        hmp = lambda c: self.qmp.cmd('human-monitor-command', **{'command-line': c})
        self.move_to(x, y)
        hmp(f'mouse_button {button}')
        time.sleep(0.1)
        hmp('mouse_button 0')
        time.sleep(0.3)

    def wheel(self, x, y, notches):
        """Turn the wheel @notches at logical screen point (x, y) (+ scrolls down)"""
        self.move_to(x, y)
        for _ in range(abs(notches)):
            self.hmp(f'mouse_move 0 0 {-1 if notches > 0 else 1}')
            time.sleep(0.15)
        time.sleep(0.3)

    def drag(self, x0, y0, x1, y1, steps=24, button=1):
        """Press @button at (x0, y0), move to (x1, y1) in @steps, release (a stroke)"""
        self.move_to(x0, y0)
        self.hmp(f'mouse_button {button}')
        time.sleep(0.3)
        for i in range(1, steps + 1):
            dx = round((x1 - x0) * i / steps) - round((x1 - x0) * (i - 1) / steps)
            dy = round((y1 - y0) * i / steps) - round((y1 - y0) * (i - 1) / steps)
            self.hmp(f'mouse_move {dx} {dy}')
            time.sleep(0.15)
        time.sleep(0.3)
        self.hmp('mouse_button 0')
        time.sleep(0.3)

    def keys(self, names):
        for k in names.split():
            self.qmp.key(*k.split('-'))
            time.sleep(0.1)

    def close(self, keep=True):
        if (self.wav or self.rec or '-audiodev' in self.extra) and self.qmp and self.q.poll() is None:
            # quit cleanly: QEMU finishes the WAV header
            self.qmp.s.settimeout(3)
            try:
                self.qmp.cmd('quit')
            except (OSError, ValueError):
                pass                   # QMP can disconnect before acknowledging quit
            try:
                self.q.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.q.terminate()
                try:
                    self.q.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
        if self.q.poll() is None:
            self.q.kill()
        self.q.wait()
        self.stop_pulse()
        if self.dbus_audio:
            self.dbus_audio.close()
        if not keep:
            shutil.rmtree(self.work, ignore_errors=True)


def vga_args(name):
    """QEMU arguments for the display adapter @name: a -vga type, or a -device"""
    if name in ('std', 'cirrus', 'vmware', 'qxl', 'virtio', 'none'):
        return ('-vga', name)
    return ('-vga', 'none', '-device', name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--put', action='append', default=[])
    ap.add_argument('--mem', type=int, default=2048)
    ap.add_argument('--smp', type=int, default=2)
    ap.add_argument('--timeout', type=int, default=120)
    ap.add_argument('--data-mb', type=int, default=1024)
    ap.add_argument('--keep')
    ap.add_argument('--img', default=os.path.join(ROOT, 'build', 'nova.img'))
    ap.add_argument('--wav')
    ap.add_argument('--rec', help='WAV for the guest microphone (PulseAudio or QEMU D-Bus audio on macOS)')
    ap.add_argument('--net', action='store_true', help='a network card on QEMU user networking (the host is 10.0.2.2)')
    ap.add_argument('--display', default='std',
                    help='the display adapter: a -vga name (std, cirrus, vmware, qxl, virtio) or a -device name (bochs-display)')
    ap.add_argument('--extra', action='append', default=[], help='more QEMU arguments (split like a shell)')
    ap.add_argument('--monitors', type=int, default=1,
                    help='monitors: each one past the first is a QEMU secondary-vga (screenshots save one PNG per monitor)')
    ap.add_argument('commands', nargs='*')
    a = ap.parse_args()

    try:
        nova = Nova(a.img, a.keep, [p.split('=', 1) for p in a.put], a.mem, a.smp, a.data_mb, a.wav, net=a.net,
                    vga=vga_args(a.display), rec=a.rec, extra_args=[x for e in a.extra for x in shlex.split(e)] +
                    [x for i in range(2, a.monitors + 1) for x in ('-device', f'secondary-vga,id=head{i}')])
    except RuntimeError as e:
        sys.exit(str(e))
    try:
        for c in a.commands:
            if c.startswith('!shot '):
                nova.shot(os.path.join(nova.work, c[6:].strip()))
                print(f'### screenshot {os.path.join(nova.work, c[6:].strip())}', flush=True)
                continue
            if c.startswith('!wait '):
                time.sleep(float(c[6:]))
                continue
            if c.startswith('!type '):      # type without waiting (\n, \e: Enter, Esc)
                text = c[6:].replace('\\n', '\n')
                for i, part in enumerate(text.split('\\e')):
                    if i:
                        nova.qmp.key('esc')
                        time.sleep(0.1)
                    nova.qmp.type(part)
                continue
            if c.startswith('!done '):      # wait for the running command to end
                t0 = time.time()
                got, ok = nova.wait_command(float(c[6:]))
                print(got.replace('\n[TERM-DONE]\n', '').rstrip(), flush=True)
                print(f'### {"done" if ok else "TIMEOUT"} in {time.time() - t0:.1f}s', flush=True)
                if ok and nova.command_exit_code is not None:
                    print(f'### guest exit code {nova.command_exit_code}', flush=True)
                continue
            if c.startswith('!click '):     # !click X Y: left click at a logical screen point
                x, y = (int(v) for v in c[7:].split()[:2])
                nova.click(x, y)
                continue
            if c.startswith('!wheel '):     # !wheel X Y N: N notches (+ scrolls down) at a point
                x, y, n = (int(v) for v in c[7:].split()[:3])
                nova.wheel(x, y, n)
                continue
            if c.strip() == '!reboot':
                print('### !reboot', flush=True)
                print(nova.reboot(), flush=True)
                continue
            if c.startswith('!keys '):
                nova.keys(c[6:])
                continue
            if c.startswith('!bg '):       # type a command and leave it running
                nova.begin_command()
                print(f'### (running) {c[4:]}', flush=True)
                nova.qmp.type(c[4:] + '\n')
                continue
            print(f'### {c}', flush=True)
            t0 = time.time()
            got, ok = nova.run(c, a.timeout)
            print(got, flush=True)
            print(f'### {"done" if ok else "TIMEOUT"} in {time.time() - t0:.1f}s', flush=True)
            if ok and nova.command_exit_code is not None:
                print(f'### guest exit code {nova.command_exit_code}', flush=True)
        if a.keep:
            tail = nova.sr.read_new()
            if tail.strip():
                print(tail)
    finally:
        nova.close(keep=bool(a.keep))


if __name__ == '__main__':
    main()

"""Sharing the graphics card with other programs by lock files in one folder (VOICES_LOCK_DIR, default work/voices/locks). The card is ours only while pc_reserve.lock is ours and
pc_game.lock is absent. Ours: it starts with "sshd-quest voices". It is created only where there is none, and only the exact lock this
process created is ever removed."""
import os, time

PREFIX = 'sshd-quest voices'


def default_dir():
    d = os.environ.get('VOICES_LOCK_DIR') or os.path.join('work', 'voices', 'locks')
    os.makedirs(d, exist_ok=True)
    return d


class PcLock:
    """turn_minutes 0: never takes or removes the lock, works only while somebody has put ours there. Else: takes it for turns of that length
    and stays away for rest_minutes between them."""

    def __init__(self, folder, turn_minutes=0, rest_minutes=None, mine=None, turn_end=None, clock=time.time, sleep=time.sleep, log=print):
        self.folder, self.turn = folder, turn_minutes * 60
        self.rest = self.turn if rest_minutes is None else rest_minutes * 60
        self.mine, self.end, self.clock, self.sleep, self.log = mine, turn_end, clock, sleep, log
        self.used, self.rest_until = 0.0, 0.0   # seconds of the running turn already spent; no new turn before this time
        self.taken_at = None

    def path(self, name):
        return os.path.join(self.folder, name)

    def game(self):
        return os.path.exists(self.path('pc_game.lock'))

    def text(self):
        try:
            with open(self.path('pc_reserve.lock'), encoding='utf-8', errors='replace') as f:
                return f.read().strip()
        except FileNotFoundError:
            return None

    def refusal(self):
        """'' if a worker may run now, else why not"""
        if not os.path.isdir(self.folder):
            return 'the lock folder %s is not there' % self.folder
        if self.game():
            return 'pc_game.lock is there'
        text = self.text()
        if text is None:
            return 'no pc_reserve.lock of ours'
        if self.mine is not None and text != self.mine:
            return 'pc_reserve.lock is not ours: ' + text[:60]
        if not text.startswith(PREFIX):
            return 'pc_reserve.lock is not ours: ' + text[:60]
        if self.end is not None and self.clock() >= self.end:
            return 'the turn is over'
        return ''

    def take(self):
        """turn mode: create the lock -> True if we hold it"""
        if self.mine is not None and self.text() == self.mine:
            return True
        self.mine = None
        if self.game() or self.clock() < self.rest_until:
            return False
        mine = '%s pid %d %s' % (PREFIX, os.getpid(), time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(self.clock())))
        try:
            with open(self.path('pc_reserve.lock'), 'x', encoding='utf-8') as f:
                f.write(mine + '\n')
        except FileExistsError:
            return False
        self.mine, self.taken_at, self.end = mine, self.clock(), self.clock() + self.turn - self.used
        if self.game():   # (it appeared while we were taking ours)
            self.release()
            return False
        self.log('took pc_reserve.lock for %.0f min' % ((self.turn - self.used) / 60))
        return True

    def release(self):
        """give our lock back (never anybody else's). A turn that was used up is followed by the rest."""
        if not self.turn or self.mine is None:
            return
        if self.text() == self.mine:
            os.remove(self.path('pc_reserve.lock'))
            self.log('gave pc_reserve.lock back')
        self.used += self.clock() - self.taken_at
        if self.used >= self.turn - 1:
            self.used, self.rest_until = 0.0, self.clock() + self.rest
            if self.rest:
                self.log('turn over: resting %.0f min' % (self.rest / 60))
        self.mine = self.end = None

    def wait(self, stopped, poll=30):
        """until a worker may run. `stopped()` raises to give up."""
        said = None
        while True:
            stopped()
            if self.turn:
                if self.mine is not None and self.refusal():
                    self.release()
                if self.take():
                    return
                why = 'resting' if self.clock() < self.rest_until else 'pc_game.lock is there' if self.game() else 'the PC is reserved: %s' % (self.text() or '')[:60]
            else:
                why = self.refusal()
                if not why:
                    return
                if self.text() is None:   # nobody will put it there while we wait without --turn
                    from ttslib import Stop
                    raise Stop('not starting: %s (use --turn <minutes>)' % why)
            if why != said:
                self.log('waiting: ' + why)
                said = why
            self.sleep(min(poll, max(1, self.rest_until - self.clock())) if why == 'resting' else poll)

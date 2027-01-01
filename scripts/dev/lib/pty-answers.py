"""Run a command on a pseudo terminal and answer its questions.

pty-answers.py [PROMPT ANSWER]... -- COMMAND [ARG]...

Waits for each PROMPT (a fixed text at the end of the output, so it is the
question being asked) and sends ANSWER and Enter; the answer ^D ends the input
instead. Copies the output to stdout without the terminal's carriage returns.
Exit status: the command's; 98 when a question does not come within 30 s or is
asked without an answer left, 97 when the command ended before every question
was asked.
"""
import os, pty, select, signal, sys, time

split = sys.argv.index("--")
pairs, command = sys.argv[1:split], sys.argv[split + 1:]
questions = list(zip(pairs[::2], pairs[1::2]))
pid, fd = pty.fork()
if pid == 0:
    os.execvp(command[0], command)
output = b""
answered = 0          # bytes of output before the last answer
deadline = time.monotonic() + 30
while True:
    if time.monotonic() > deadline:
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
        sys.stdout.write(output.decode("utf-8", "replace").replace("\r\n", "\n"))
        print("\npty-answers: no end after 30 s; not asked: %r" % [q for q, _ in questions])
        sys.exit(98)
    if select.select([fd], [], [], 0.2)[0]:
        try:
            data = os.read(fd, 65536)
        except OSError:       # Linux: the other side is closed
            data = b""
        if not data:
            break
        output += data
    if questions and output[answered:].rstrip().endswith(questions[0][0].encode()):
        answer = questions.pop(0)[1]
        answered = len(output)
        os.write(fd, b"\x04" if answer == "^D" else answer.encode() + b"\n")
        deadline = time.monotonic() + 30
status = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
sys.stdout.write(output.decode("utf-8", "replace").replace("\r\n", "\n"))
if questions:
    print("\npty-answers: not asked: %r" % [q for q, _ in questions])
    sys.exit(97)
sys.exit(status)

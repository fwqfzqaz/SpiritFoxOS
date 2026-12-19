"""子进程封装：继承标准输入输出，保持现有脚本的行为与退出码。"""
import subprocess

from . import ui


def run(command, cwd=None, env=None):
    """运行命令并透传输出，返回退出码；找不到可执行文件时返回 127。"""
    argv = [str(part) for part in command]
    ui.detail('$ ' + ' '.join(argv))
    try:
        return subprocess.call(argv, cwd=str(cwd) if cwd else None, env=env)
    except FileNotFoundError as exc:
        ui.err('找不到可执行文件：' + str(exc))
        return 127

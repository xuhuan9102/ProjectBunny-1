
import argparse
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
from threading import Thread


def workspace_path(explicit):
    selected = explicit or os.environ.get("PROJECTBUNNY_WORKSPACE")
    if selected:
        path = Path(selected).expanduser().resolve()
        if (path / "scripts" / "dx12-mcp.py").is_file():
            return path
        raise ValueError(f"No ProjectBunny DX12 bridge under {path}")
    for here in (Path.cwd(), Path(__file__).resolve().parent):
        for path in (here, *here.parents):
            if (path / "scripts" / "dx12-mcp.py").is_file():
                return path
    raise ValueError("Pass --workspace or set PROJECTBUNNY_WORKSPACE to the ProjectBunny checkout")


class Bridge:
    def __init__(self, workspace, pid, timeout):
        cmd = [sys.executable, "-B", "-X", "utf8", str(workspace / "scripts" / "dx12-mcp.py"), "stdio"]
        if pid is not None:
            cmd.extend(("--pid", str(pid)))
        self.child = subprocess.Popen(cmd, cwd=workspace, encoding="utf-8", stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        self.replies = queue.Queue()
        self.request_id = 0
        self.timeout = timeout
        Thread(target=self.consume, daemon=True).start()

    def consume(self):
        try:
            for line in self.child.stdout:
                if line.strip():
                    self.replies.put(json.loads(line))
        except (OSError, ValueError) as error:
            self.replies.put(error)
        finally:
            self.replies.put(None)

    def send(self, message):
        self.child.stdin.write(json.dumps({"jsonrpc": "2.0", **message}, ensure_ascii=False) + "\n")
        self.child.stdin.flush()

    def request(self, method, params=None):
        self.request_id += 1
        request_id = self.request_id
        self.send({"id": request_id, "method": method, "params": params or {}})
        try:
            while True:
                reply = self.replies.get(timeout=self.timeout)
                if reply is None:
                    raise RuntimeError("The DX12 bridge exited before it replied")
                if isinstance(reply, Exception):
                    raise RuntimeError(f"Invalid bridge output: {reply}") from reply
                if reply.get("id") == request_id:
                    break
        except queue.Empty as error:
            raise RuntimeError(f"Timeout waiting for {method}. Check target status before repeating an action.") from error
        if "error" in reply:
            raise RuntimeError(json.dumps(reply["error"], ensure_ascii=False))
        return reply["result"]

    def initialize(self):
        self.request("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                   "clientInfo": {"name": "projectbunny-dx12-skill", "version": "1"}})
        self.send({"method": "notifications/initialized"})

    def call(self, tool, arguments):
        if not isinstance(arguments, dict):
            raise ValueError("Tool arguments must be a JSON object")
        tool = tool if tool.startswith("dx12_") else f"dx12_{tool}"
        result = self.request("tools/call", {"name": tool, "arguments": arguments})
        if result.get("isError"):
            raise RuntimeError(json.dumps(result["content"], ensure_ascii=False))
        if "structuredContent" in result:
            return result["structuredContent"]
        content = result.get("content", [])
        if len(content) == 1 and content[0].get("type") == "text":
            try:
                return json.loads(content[0]["text"])
            except ValueError:
                return content[0]["text"]
        return content

    def close(self):
        try:
            self.child.stdin.close()
        except BrokenPipeError:
            pass
        try:
            self.child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.child.kill()
            self.child.wait()
        self.child.stdout.close()


def print_json(value):
    print(json.dumps(value, ensure_ascii=False, separators=(",", ":")), flush=True)


def main():
    parser = argparse.ArgumentParser(description="Call the ProjectBunny DX12 stdio bridge from its working checkout.")
    parser.add_argument("--workspace")
    parser.add_argument("--pid", type=int)
    parser.add_argument("--timeout", type=float, default=25)
    subparsers = parser.add_subparsers(dest="action", required=True)
    list_parser = subparsers.add_parser("list")
    list_parser.add_argument("--tool")
    call_parser = subparsers.add_parser("call")
    call_parser.add_argument("tool")
    call_parser.add_argument("arguments", nargs="?", default="{}", help="JSON object, or - to read stdin")
    subparsers.add_parser("session", help="Read one tool request per JSON line from stdin")
    args = parser.parse_args()
    bridge = Bridge(workspace_path(args.workspace), args.pid, args.timeout)
    try:
        bridge.initialize()
        if args.action == "list":
            tools = bridge.request("tools/list")["tools"]
            if args.tool:
                requested = args.tool if args.tool.startswith("dx12_") else f"dx12_{args.tool}"
                matches = [tool for tool in tools if tool["name"] == requested]
                if not matches:
                    raise ValueError(f"Tool unavailable in this checkout: {requested}")
                print_json(matches[0])
            else:
                print_json([{"name": tool["name"], "description": tool["description"]} for tool in tools])
        elif args.action == "call":
            raw = sys.stdin.read() if args.arguments == "-" else args.arguments
            print_json(bridge.call(args.tool, json.loads(raw)))
        else:
            for line in sys.stdin:
                if not line.strip():
                    continue
                try:
                    request = json.loads(line)
                    print_json({"result": bridge.call(request["tool"], request.get("arguments", {}))})
                except (KeyError, RuntimeError, ValueError) as error:
                    print_json({"error": str(error)})
    finally:
        bridge.close()


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)

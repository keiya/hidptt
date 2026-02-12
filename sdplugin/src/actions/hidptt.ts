import net from "node:net";
import { action, KeyDownEvent, KeyUpEvent, SingletonAction } from "@elgato/streamdeck";

const PORT = 49820;
const HOST = "127.0.0.1";

function sendCommand(cmd: string): void {
	const sock = net.createConnection({ host: HOST, port: PORT }, () => {
		sock.end(cmd + "\n");
	});
	sock.on("error", (err) => {
		console.error(`hidptt: ${err.message}`);
	});
}

@action({ UUID: "com.keiya.hidptt.ptt" })
export class HidPtt extends SingletonAction {
	override async onKeyDown(_ev: KeyDownEvent): Promise<void> {
		sendCommand("down");
	}

	override async onKeyUp(_ev: KeyUpEvent): Promise<void> {
		sendCommand("up");
	}
}

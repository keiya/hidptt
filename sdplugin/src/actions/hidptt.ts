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

function buildDownCmd(settings: HidPttSettings): string {
	const key = settings.key || "45"; // default F12
	const mods =
		(settings.modCtrl ? 0x01 : 0) |
		(settings.modShift ? 0x02 : 0) |
		(settings.modAlt ? 0x04 : 0) |
		(settings.modGui ? 0x08 : 0);

	if (mods === 0) {
		return `down ${key}`;
	}
	return `down ${mods.toString(16)} ${key}`;
}

@action({ UUID: "com.keiya.hidptt.ptt" })
export class HidPtt extends SingletonAction<HidPttSettings> {
	override async onKeyDown(ev: KeyDownEvent<HidPttSettings>): Promise<void> {
		sendCommand(buildDownCmd(ev.payload.settings));
	}

	override async onKeyUp(_ev: KeyUpEvent<HidPttSettings>): Promise<void> {
		sendCommand("up");
	}
}

type HidPttSettings = {
	key?: string;
	modCtrl?: boolean;
	modShift?: boolean;
	modAlt?: boolean;
	modGui?: boolean;
};

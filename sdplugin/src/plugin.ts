import streamDeck from "@elgato/streamdeck";
import { HidPtt } from "./actions/hidptt";

streamDeck.actions.registerAction(new HidPtt());
streamDeck.connect();

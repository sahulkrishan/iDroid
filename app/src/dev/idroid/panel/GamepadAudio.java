// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbEndpoint;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Build;
import android.view.InputDevice;

import java.util.Collection;

/** Identify a headset on a controller, not just a headset present alongside one. */
final class GamepadAudio {
    static AudioDeviceInfo headset(Context context) {
        try {
            AudioManager audio = context.getSystemService(AudioManager.class);
            Collection<UsbDevice> devices = null;
            AudioDeviceInfo selected = null;
            for (AudioDeviceInfo output : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                // A generic USB audio port can instead be a speaker or actuator.
                // InputDevice exposes no Bluetooth address to match against a sink.
                if (output.getType() != AudioDeviceInfo.TYPE_USB_HEADSET) continue;
                if (devices == null) {
                    UsbManager usb = context.getSystemService(UsbManager.class);
                    if (usb == null) return null;
                    devices = usb.getDeviceList().values();  // descriptors only, no open or claim
                }
                String address = Build.VERSION.SDK_INT >= 28 ? output.getAddress() : "";
                String name = output.getProductName().toString().trim();
                if (name.equalsIgnoreCase(Build.MODEL)) name = "";  // Android's unnamed port fallback
                UsbDevice owner = null;
                for (UsbDevice device : devices) {
                    if (!identifies(address, name, device.getDeviceName(), device.getManufacturerName(),
                            device.getProductName())) continue;
                    if (owner != null) return null;
                    owner = device;
                }
                if (owner == null || !controllerAudio(owner) || !oneController(owner)) continue;
                if (selected != null) return null;
                selected = output;
            }
            return selected;
        } catch (SecurityException | IllegalArgumentException | IllegalStateException | UnsupportedOperationException e) {
            // Enumeration unavailable, or a device disappeared between queries.
            return null;
        }
    }

    // USB addresses are usually ALSA card/device numbers, not USB bus paths.
    // When there is no path, insist on the complete USB product label. Neither
    // a controller brand nor even a matching InputDevice name identifies a port.
    static boolean identifies(String address, String name, String path, String maker, String product) {
        if (address.startsWith("/dev/bus/usb/")) return address.equals(path);
        if (name.isEmpty() || product == null || product.trim().isEmpty()) return false;
        product = product.trim();
        return name.equalsIgnoreCase(product) || (maker != null && name.equalsIgnoreCase(maker.trim() + " " + product));
    }

    private static boolean oneController(UsbDevice owner) {
        int vendor = owner.getVendorId(), product = owner.getProductId();
        if (vendor == 0 || product == 0) return false;
        boolean found = false;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice input = InputDevice.getDevice(id);
            if (!Gamepad.controller(input) || input.getVendorId() != vendor || input.getProductId() != product) continue;
            if (found) return false;
            found = true;
        }
        return found;
    }

    private static boolean controllerAudio(UsbDevice device) {
        boolean hid = false, playback = false;
        for (int i = 0; i < device.getInterfaceCount(); i++) {
            UsbInterface iface = device.getInterface(i);
            if (iface.getInterfaceClass() == UsbConstants.USB_CLASS_HID) hid = true;
            if (iface.getInterfaceClass() != UsbConstants.USB_CLASS_AUDIO || iface.getInterfaceSubclass() != 2)
                continue;  // AudioStreaming, not AudioControl or MIDI
            for (int j = 0; j < iface.getEndpointCount(); j++) {
                UsbEndpoint endpoint = iface.getEndpoint(j);
                if (playback(endpoint.getDirection(), endpoint.getAttributes())) playback = true;
            }
        }
        return hid && playback;
    }

    static boolean playback(int direction, int attributes) {
        // Isochronous OUT data, not a microphone's explicit feedback endpoint.
        return direction == UsbConstants.USB_DIR_OUT
                && (attributes & UsbConstants.USB_ENDPOINT_XFERTYPE_MASK) == UsbConstants.USB_ENDPOINT_XFER_ISOC
                && (attributes & 0x30) != 0x10;
    }
}

import Foundation

/// The guest Mac's Bluetooth controller, bridged to this iPhone/iPad's
/// CoreBluetooth (see ios/Henge/Native/henge-bt.m).
///
/// On by default: the point of the virtual controller is that Bluetooth
/// shows up in the guest at all. Turn it off in Settings and the next
/// Mac session starts without the bridge -- the guest still sees the
/// controller (it is a USB device, not a Swift object), but nothing it
/// advertises or scans for ever reaches the host radio.
///
/// What works in this phase: Bluetooth appears in the guest, and BLE
/// discovery works both ways -- the guest sees nearby BLE devices, and
/// nearby devices can see the guest's name and service UUIDs (that is
/// all iOS lets an app advertise; the guest's manufacturer data does
/// not go out). BLE connections, classic Bluetooth, and AirDrop do
/// not: see docs/bluetooth-airdrop.md.
enum HengeBluetoothBridge {
    static let enabledKey = "henge.bluetooth.enabled"

    /// Attach the bridge to the running Mac. Call after a successful
    /// boot or resume; a no-op when Bluetooth is off or there is no
    /// controller (HV_NO_BT=1). The first call is also when iOS shows
    /// the Bluetooth permission prompt.
    static func attachIfEnabled() {
        guard UserDefaults.standard.object(forKey: enabledKey) as? Bool ?? true else { return }
        henge_bt_attach()
    }

    static func detach() {
        henge_bt_detach()
    }

    /// One line for Settings, read when the view renders.
    static var status: String {
        String(cString: henge_bt_status())
    }
}

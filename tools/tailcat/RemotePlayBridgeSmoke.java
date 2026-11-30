package com.limelight.nvstream;

import org.json.JSONArray;

import java.io.ByteArrayOutputStream;
import java.io.FileInputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/** Runs the Moonlight bridge in an isolated Android runtime process. */
public final class RemotePlayBridgeSmoke {
    public static void main(String[] args) throws Exception {
        int base = Integer.parseInt(args[0]);
        checkObservations();
        ByteArrayOutputStream config = new ByteArrayOutputStream();
        try (FileInputStream input = new FileInputStream(args[1])) {
            byte[] buf = new byte[4096];
            for (int n; (n = input.read(buf)) != -1; ) {
                config.write(buf, 0, n);
            }
        }
        String json = new String(config.toByteArray(), StandardCharsets.UTF_8);
        byte[] want = "game-stream-channel".getBytes(StandardCharsets.UTF_8);
        for (int run = 0; run < 2; run++) {
            try (RemotePlayBridge bridge = new RemotePlayBridge(json, base)) {
                if (bridge.probeNetworkPath(5_000_000_000L) != StreamNetworkPath.RELAY) {
                    throw new AssertionError("Tailcat path probe did not report the test relay");
                }
                StreamNetworkPath.Observation path = bridge.getNetworkPath();
                if (path.path != StreamNetworkPath.RELAY || path.relayRegionId != 1 ||
                        !path.address.endsWith(":" + args[2])) {
                    throw new AssertionError("The relay observation did not identify the test server");
                }
                try (Socket tcp = new Socket(RemotePlayBridge.HOST, base)) {
                    tcp.setSoTimeout(10_000);
                    tcp.getOutputStream().write(want);
                    tcp.shutdownOutput();
                    ByteArrayOutputStream reply = new ByteArrayOutputStream();
                    byte[] buf = new byte[1024];
                    for (int n; (n = tcp.getInputStream().read(buf)) != -1; ) {
                        reply.write(buf, 0, n);
                    }
                    if (!Arrays.equals(want, reply.toByteArray())) {
                        throw new AssertionError("TCP payload mismatch");
                    }
                }
                try (DatagramSocket udp = new DatagramSocket()) {
                    udp.setSoTimeout(10_000);
                    InetAddress loopback = InetAddress.getByName(RemotePlayBridge.HOST);
                    udp.send(new DatagramPacket(want, want.length, loopback, base + 9));
                    byte[] buf = new byte[1024];
                    DatagramPacket reply = new DatagramPacket(buf, buf.length);
                    udp.receive(reply);
                    if (reply.getPort() != base + 9 || !Arrays.equals(want, Arrays.copyOf(buf, reply.getLength()))) {
                        throw new AssertionError("UDP payload or source port mismatch");
                    }
                }
            }
        }
        System.out.println("Android bridge path probe, TCP, UDP and reopen passed");
    }

    private static void checkObservations() throws Exception {
        StreamNetworkPath.Observation direct = StreamNetworkPath.Observation.fromTailcatProbe(
                "{\"endpoint\":\"[2001:db8::3]:4444\",\"derp_region_id\":0}", null, 1);
        if (direct.path != StreamNetworkPath.P2P || !direct.address.equals("[2001:db8::3]:4444")) {
            throw new AssertionError("IPv6 peer address or P2P classification was lost");
        }
        JSONArray regions = new JSONArray("[{\"RegionID\":302,\"Nodes\":[" +
                "{\"HostName\":\"first.example\"},{\"HostName\":\"second.example\"}]}]");
        StreamNetworkPath.Observation relay = StreamNetworkPath.Observation.fromTailcatProbe(
                "{\"endpoint\":\"\",\"derp_region_id\":302,\"derp_region_code\":\"sfo\"}", regions, 1);
        if (relay.path != StreamNetworkPath.RELAY || relay.relayRegionId != 302 ||
                !relay.relayRegionCode.equals("sfo") || !relay.address.isEmpty()) {
            throw new AssertionError("A regional relay probe should not guess which node was selected");
        }
    }
}

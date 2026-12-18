package com.youkong.audio_server.service;

import com.youkong.audio_server.dto.SignalingMessage;
import org.eclipse.paho.client.mqttv3.MqttConnectOptions;
import org.junit.Test;

import java.lang.reflect.Field;
import java.util.Arrays;
import java.util.List;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

public class MqttSignalingServiceTest {

    @SuppressWarnings("SameParameterValue")
    private static void setField(Object target, String name, Object value) {
        try {
            Field field = target.getClass().getDeclaredField(name);
            field.setAccessible(true);
            field.set(target, value);
        } catch (ReflectiveOperationException error) {
            throw new AssertionError(error);
        }
    }

    @Test
    public void publisherReconnectsWithConfiguredBrokerOptions() {
        MqttSignalingService service = new MqttSignalingService();
        setField(service, "brokerUrl", "tcp://broker-a:1883,tcp://broker-b:1883");
        setField(service, "mqttUsername", "publisher");
        setField(service, "mqttPassword", "secret");
        setField(service, "mqttConnectionTimeout", 12);
        setField(service, "mqttKeepAliveInterval", 24);
        setField(service, "mqttCleanSession", false);

        MqttConnectOptions options = service.buildPublisherConnectOptions();

        assertTrue(options.isAutomaticReconnect());
        assertFalse(options.isCleanSession());
        assertEquals(12, options.getConnectionTimeout());
        assertEquals(24, options.getKeepAliveInterval());
        assertEquals("publisher", options.getUserName());
        assertArrayEquals("secret".toCharArray(), options.getPassword());
        assertArrayEquals(
                new String[] {"tcp://broker-a:1883", "tcp://broker-b:1883"},
                options.getServerURIs());
    }

    @Test
    public void configuredTurnIsPublishedToWebAppAndDevice() {
        MqttSignalingService service = new MqttSignalingService();
        setField(service, "iceServersConfig",
                "turn:turn.vcall.75prc.cn:3478,youkongcall,test-credential");

        List<SignalingMessage.IceServer> servers = service.parseIceServers();

        assertEquals(1, servers.size());
        assertEquals(Arrays.asList("turn:turn.vcall.75prc.cn:3478"), servers.get(0).getUrls());
        assertEquals("youkongcall", servers.get(0).getUsername());
        assertEquals("test-credential", servers.get(0).getCredential());
    }
}

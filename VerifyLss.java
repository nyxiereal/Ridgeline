import dev.vox.lss.common.farplayers.FarPlayerWire;
import dev.vox.lss.common.region.ColumnStampsWire;
import dev.vox.lss.common.region.RegionSummaryWire;
import dev.vox.lss.common.wire.IdentityCodec;
import dev.vox.lss.common.wire.WireSectionCursor;
import dev.vox.lss.networking.payloads.*;
import io.netty.buffer.Unpooled;
import java.nio.file.*;
import java.util.*;
import net.minecraft.network.FriendlyByteBuf;
import net.minecraft.network.codec.StreamCodec;

/** Decodes the messages that test_lods.mjs collected with the LSS client's own classes. */
class VerifyLss {
    static final Map<String, Integer> COUNTS = new TreeMap<>();

    static <T> T decode(StreamCodec<FriendlyByteBuf, T> codec, FriendlyByteBuf buf) {
        T value = codec.decode(buf);
        // Minecraft drops the connection when a payload leaves bytes unread.
        assert !buf.isReadable() : buf.readableBytes() + " bytes left";
        return value;
    }

    static void column(byte[] body) {
        var column = WireSectionCursor.parse(body, WireSectionCursor.Layout.V20);
        for (String name : column.dictionary()) {
            IdentityCodec.validate(name);
            var parsed = IdentityCodec.parse(name);
            var properties = new LinkedHashMap<String, String>();
            for (var p : parsed.properties()) properties.put(p.getKey(), p.getValue());
            assert IdentityCodec.canonical(parsed.name(), properties).equals(name) : name;
        }
        // The client's writer produces the same bytes from what its reader understood.
        assert Arrays.equals(WireSectionCursor.emit(column, WireSectionCursor.Layout.V20), body);
    }

    public static void main(String[] args) throws Exception {
        try (var files = Files.list(Path.of("build/messages"))) {
            for (Path file : files.sorted().toList()) {
                String type = file.getFileName().toString().replaceAll("\\..*", "");
                if (type.startsWith("dh_")) continue;
                var buf = new FriendlyByteBuf(Unpooled.wrappedBuffer(Files.readAllBytes(file)));
                long now = System.currentTimeMillis() / 1000 + 365 * 86400;
                switch (type) {
                    case "session_config" -> {
                        var c = decode(SessionConfigS2CPayload.CODEC, buf);
                        assert c.protocolVersion() == 20 : c;
                    }
                    case "voxel_column" -> {
                        var c = decode(VoxelColumnS2CPayload.CODEC, buf);
                        column(c.codec() == 0 ? c.shippedSections() : ZstdWireSupport.decompress(c.shippedSections(), c.rawSize()));
                    }
                    case "batch_response" -> decode(BatchResponseS2CPayload.CODEC, buf);
                    case "dirty_columns" -> decode(DirtyColumnsS2CPayload.CODEC, buf);
                    case "region_summary" -> RegionSummaryWire.decodeSummary(decode(RegionSummaryS2CPayload.CODEC, buf).body());
                    case "col_stamps" -> ColumnStampsWire.decode(decode(ColumnStampsS2CPayload.CODEC, buf).body(), now);
                    case "far_player_roster" -> FarPlayerWire.decodeRoster(decode(FarPlayerRosterS2CPayload.CODEC, buf).body());
                    case "far_player_updates" -> FarPlayerWire.decodeUpdates(decode(FarPlayerUpdatesS2CPayload.CODEC, buf).body());
                    default -> throw new AssertionError(type);
                }
                COUNTS.merge(type, 1, Integer::sum);
            }
        }
        assert COUNTS.size() == 8 : COUNTS;
        COUNTS.forEach((type, n) -> System.out.println("lss:" + type + ": " + n + " messages decoded"));
    }
}

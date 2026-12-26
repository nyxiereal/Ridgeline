import java.nio.file.*;
import java.util.TreeMap;
import com.seibel.distanthorizons.core.multiplayer.fullData.FullDataPayload;
import com.seibel.distanthorizons.core.network.messages.base.SessionConfigMessage;
import io.netty.buffer.Unpooled;
import com.seibel.distanthorizons.core.network.messages.MessageRegistry;
import com.seibel.distanthorizons.core.network.messages.fullData.FullDataSplitMessage;
import com.seibel.distanthorizons.core.sql.dto.FullDataSourceV2DTO;
import com.seibel.distanthorizons.core.util.FullDataPointUtil;

class Verify {
    public static void main(String[] args) throws Exception {
        for (String file : new String[]{"level", "split", "update", "config", "response", "beacon"}) {
            var buf = Unpooled.wrappedBuffer(Files.readAllBytes(Path.of("build", file + ".bin")));
            assert buf.readShort() == 17;
            // A trackable message constructor needs a running world. Decode its payload separately.
            if (file.equals("response") || file.equals("beacon")) {
                assert buf.readShort() == 8;
                assert buf.readInt() == 0x12345678;
                assert buf.readBoolean();
                var payload = new FullDataPayload();
                payload.decode(buf);
                assert payload.dtoBufferId == 0x12345678;
                assert payload.beaconBeams.size() == (file.equals("beacon") ? 1 : 0);
                assert !buf.isReadable();
                System.out.println("FullDataPayload");
                continue;
            }
            var message = MessageRegistry.INSTANCE.createMessage(buf.readShort());
            message.decode(buf);
            assert !buf.isReadable();
            System.out.println(message.getClass().getSimpleName());
            if (message instanceof SessionConfigMessage session) {
                assert session.config.getGeneratorPlan().name().equals("CHUNKS_ONLY");
                assert session.config.getMaxGenerationRequestDistance() == 64;
                assert session.config.getGenerationRequestRateLimit() == 2;
                assert session.config.getSynchronizeOnLoad();
                assert session.config.isRealTimeUpdatesEnabled();
            }
            if (message instanceof FullDataSplitMessage split) {
                assert split.isFirst && split.bufferId == 0x12345678;
                try (var dto = FullDataSourceV2DTO.CreateEmptyDataSourceForDecoding()) {
                    dto.decode(split.buffer);
                    assert !split.buffer.isReadable();
                    try (var data = dto.createUnitTestDataSource()) {
                        for (int x = 0; x < 64; x++) for (int z = 0; z < 64; z++) {
                            var column = data.dataPoints[x * 64 + z];
                            assert column.size() == 3 : column;
                            long air = column.getLong(0);
                            assert FullDataPointUtil.getHeight(air) == 368;
                            assert FullDataPointUtil.getBottomY(air) == 16;
                            assert FullDataPointUtil.getId(air) == 0;
                            long point = column.getLong(2);
                            assert FullDataPointUtil.getId(point) == 1 + x % 2;
                            assert FullDataPointUtil.getHeight(point) == 15;
                            assert FullDataPointUtil.getBottomY(point) == 0;
                            assert FullDataPointUtil.getSkyLight(point) == 15;
                            assert FullDataPointUtil.getBlockLight(point) == 3;
                        }
                        assert dto.dataChecksum == data.hashCode();
                    }
                }
            }
        }

        verifyMessages();
        verifySection("lz4", 0);
        if (Files.exists(Path.of("build/compressed.bin"))) verifySection("compressed", 3);
        verifySection("custom", 1);
        verifySection("multi", 24);
        verifySection("large", 384);
    }

    // test_lods.mjs leaves samples of every message it saw.
    private static void verifyMessages() throws Exception {
        var counts = new TreeMap<String, Integer>();
        try (var files = Files.list(Path.of("build/messages"))) {
            for (Path file : files.filter(f -> f.getFileName().toString().startsWith("dh_")).sorted().toList()) {
                var buf = Unpooled.wrappedBuffer(Files.readAllBytes(file));
                assert buf.readShort() == 17;
                int type = buf.readShort();
                String name;
                if (type == 6 || type == 8) {
                    // These answer a request by its future, which needs a running session.
                    buf.readInt();
                    if (type == 6) {
                        int code = buf.readInt();
                        assert code >= 0 && code <= 3;
                        buf.skipBytes(buf.readUnsignedShort());
                    } else if (buf.readBoolean()) new FullDataPayload().decode(buf);
                    name = type == 6 ? "error" : "response";
                } else {
                    var message = MessageRegistry.INSTANCE.createMessage(type);
                    message.decode(buf);
                    name = message.getClass().getSimpleName();
                }
                assert !buf.isReadable() : file;
                counts.merge(name, 1, Integer::sum);
            }
        }
        assert counts.size() == 7 : counts; // Every type a server sends.
        System.out.println(counts);
    }

    private static void verifySection(String file, int runs) throws Exception {
        var buf = Unpooled.wrappedBuffer(Files.readAllBytes(Path.of("build", file + ".bin")));
        try (var dto = FullDataSourceV2DTO.CreateEmptyDataSourceForDecoding()) {
            dto.decode(buf);
            assert !buf.isReadable();
            try (var data = dto.createUnitTestDataSource()) {
                for (var column : data.dataPoints) {
                    assert column.size() == runs || runs == 0;
                    if (file.equals("custom")) assert FullDataPointUtil.getSkyLight(column.getLong(0)) == 7;
                }
                assert dto.dataChecksum == data.hashCode();
            }
        }
        System.out.println(file + ": 4096 columns and their checksum match");
    }
}

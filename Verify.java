import java.nio.file.*;
import com.seibel.distanthorizons.core.multiplayer.fullData.FullDataPayload;
import com.seibel.distanthorizons.core.network.messages.base.SessionConfigMessage;
import io.netty.buffer.Unpooled;
import com.seibel.distanthorizons.core.network.messages.MessageRegistry;
import com.seibel.distanthorizons.core.network.messages.fullData.FullDataSplitMessage;
import com.seibel.distanthorizons.core.sql.dto.FullDataSourceV2DTO;
import com.seibel.distanthorizons.core.util.FullDataPointUtil;

class Verify {
    public static void main(String[] args) throws Exception {
        for (String file : new String[]{"level", "split", "config", "response"}) {
            var buf = Unpooled.wrappedBuffer(Files.readAllBytes(Path.of("build", file + ".bin")));
            assert buf.readShort() == 17;
            // A trackable message constructor needs a running world. Decode its payload separately.
            if (file.equals("response")) {
                assert buf.readShort() == 8;
                assert buf.readInt() == 0x12345678;
                assert buf.readBoolean();
                var payload = new FullDataPayload();
                payload.decode(buf);
                assert payload.dtoBufferId == 0x12345678 && payload.beaconBeams.isEmpty();
                assert !buf.isReadable();
                System.out.println("FullDataPayload");
                continue;
            }
            var message = MessageRegistry.INSTANCE.createMessage(buf.readShort());
            message.decode(buf);
            assert !buf.isReadable();
            System.out.println(message.getClass().getSimpleName());
            if (message instanceof SessionConfigMessage session) {
                assert session.config.getGeneratorPlan().name().equals("SURFACE_ONLY");
                assert session.config.getMaxGenerationRequestDistance() == 64;
                assert session.config.getGenerationRequestRateLimit() == 2;
                assert !session.config.getSynchronizeOnLoad();
            }
            if (message instanceof FullDataSplitMessage split) {
                assert split.isFirst && split.bufferId == 0x12345678;
                try (var dto = FullDataSourceV2DTO.CreateEmptyDataSourceForDecoding()) {
                    dto.decode(split.buffer);
                    assert !split.buffer.isReadable();
                    try (var data = dto.createUnitTestDataSource()) {
                        for (int x = 0; x < 64; x++) for (int z = 0; z < 64; z++) {
                            var column = data.dataPoints[x * 64 + z];
                            assert column.size() == 1;
                            long point = column.getLong(0);
                            assert FullDataPointUtil.getId(point) == (x < 32 ? 0 : 1);
                            assert FullDataPointUtil.getHeight(point) == 68 + (x & ~3) + (z & ~3);
                            assert FullDataPointUtil.getBottomY(point) == 0;
                            assert FullDataPointUtil.getSkyLight(point) == 15;
                        }
                        assert dto.dataChecksum == data.hashCode();
                    }
                }
            }
        }
    }
}

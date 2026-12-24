// HAR build entry: the prebuilt libs/arm64-v8a/libmdenative.so is staged by
// packaging/build-harmony-har.sh, so hvigor only packages the ArkTS facade + type declarations.
import { harTasks } from '@ohos/hvigor-ohos-plugin';

export default {
  system: harTasks,
  plugins: []
};

package {
    import flash.display.MovieClip;

    // 只验证文档类和编译流程。没有人物素材、动作表或战斗时间轴。
    public class EntryProbe extends MovieClip {
        private var controller:Object;

        public function EntryProbe() {
            stop();
        }

        public function initFighter(value:Object):void {
            controller = value;
        }
    }
}

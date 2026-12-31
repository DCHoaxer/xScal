package
{
   import flash.display.Shape;
   import flash.display.Sprite;
   import flash.events.Event;
   import flash.utils.getDefinitionByName;
   import flash.utils.getTimer;

   // Background of the plugins screen: the art of a random season, 16 to 27, from the game's archives.
   // It is loaded like on the game's season page (SeasonsPage.as in newseasonsmenu.swf) and drifts
   // slowly from side to side. Dark and empty until the art is there.
   public class SeasonBackground extends Sprite
   {

      private static const FIRST_SEASON:int = 16;

      private static const LAST_SEASON:int = 27;

      // The game's name for the buffer its season images go into. It exists as long as the menus do.
      private static const TEXTURE_BUFFER:String = "SeasonTextureBuffer";

      // The art is 8192x1024. The season page shows it at 0.56 x 0.75; this is that shape at full height.
      private static const SCALE_Y:Number = 1080 / 1024;

      private static const SCALE_X:Number = SCALE_Y * 0.56 / 0.75;

      // The stage is 1920 wide; this covers screens up to 32:9.
      private static const VIEW_LEFT:Number = -960;

      private static const VIEW_WIDTH:Number = 3840;

      // Pixels per second. One way takes a bit under two minutes.
      private static const DRIFT_SPEED:Number = 24;

      // Longer frames, such as a loading hitch, do not make the art jump.
      private static const MAX_FRAME_MS:int = 100;

      private static const LOAD_ATTEMPTS:int = 3;

      private static const SHADE_ALPHA:Number = 0.55;

      // Seasons 21 and 27 are drawn on a light ground.
      private static const LIGHT_SHADE_ALPHA:Number = 0.78;

      private var shade:Shape = new Shape();

      // The game's ImageFixture. A new one each time: it stops working once it leaves the stage.
      private var fixture:* = null;

      private var season:int = 0;

      private var attemptsLeft:int = 0;

      // -1 moves the art to the left, 1 to the right.
      private var direction:int = -1;

      private var lastFrameAt:int = 0;

      public function SeasonBackground()
      {
         super();
         // Wider than the stage on every side, for screens that are not 16:9.
         this.graphics.beginFill(0x0D110F,1);
         this.graphics.drawRect(-1920,-1080,5760,3240);
         this.graphics.endFill();
         this.shade.graphics.beginFill(0x0D110F,1);
         this.shade.graphics.drawRect(-1920,-1080,5760,3240);
         this.shade.graphics.endFill();
         this.shade.visible = false;
         this.addChild(this.shade);
      }

      // Call after adding this to the stage.
      public function open() : void
      {
         this.lastFrameAt = getTimer();
         this.attemptsLeft = LOAD_ATTEMPTS;
         this.loadRandomSeason();
         this.addEventListener(Event.ENTER_FRAME,this.onEnterFrame);
      }

      // Call before removing this from the stage.
      public function close() : void
      {
         this.removeEventListener(Event.ENTER_FRAME,this.onEnterFrame);
         this.removeFixture();
      }

      private function get bitmap() : *
      {
         return this.fixture != null ? this.fixture.bitmapInstance : null;
      }

      private static function imagePath(season:int) : String
      {
         if(season < 18)
         {
            return "Interface/Season/Season" + season + "/Background_Season" + season + ".dds";
         }
         return "Interface/Season/Backgrounds/S" + season + "_Background.dds";
      }

      private function loadRandomSeason() : void
      {
         this.removeFixture();
         this.attemptsLeft--;
         var previous:int = this.season;
         while(this.season == previous)
         {
            this.season = FIRST_SEASON + int(Math.random() * (LAST_SEASON - FIRST_SEASON + 1));
         }
         try
         {
            var fixtureClass:Class = getDefinitionByName("ImageFixture") as Class;
            this.fixture = new fixtureClass();
            this.addChildAt(this.fixture,0);
            this.fixture.onLoadAttemptComplete = this.onLoadAttemptComplete;
            this.fixture.LoadInternal(imagePath(this.season),TEXTURE_BUFFER);
         }
         catch(failure:Error)
         {
            this.removeFixture();
         }
      }

      // Also called when the image could not be loaded; there is no bitmap then.
      private function onLoadAttemptComplete() : void
      {
         var bitmap:* = this.bitmap;
         if(bitmap == null)
         {
            if(this.attemptsLeft > 0)
            {
               this.loadRandomSeason();
            }
            return;
         }
         bitmap.scaleX = SCALE_X;
         bitmap.scaleY = SCALE_Y;
         bitmap.y = 0;
         bitmap.x = VIEW_LEFT - Math.random() * (bitmap.width - VIEW_WIDTH);
         this.direction = Math.random() < 0.5 ? -1 : 1;
         this.shade.alpha = this.season == 21 || this.season == 27 ? LIGHT_SHADE_ALPHA : SHADE_ALPHA;
         this.shade.visible = true;
      }

      private function onEnterFrame(event:Event) : void
      {
         var now:int = getTimer();
         var elapsed:int = Math.min(now - this.lastFrameAt,MAX_FRAME_MS);
         this.lastFrameAt = now;
         var bitmap:* = this.bitmap;
         if(bitmap == null)
         {
            return;
         }
         var leftmost:Number = VIEW_LEFT - (bitmap.width - VIEW_WIDTH);
         var moved:Number = bitmap.x + this.direction * DRIFT_SPEED * elapsed / 1000;
         if(moved <= leftmost)
         {
            this.direction = 1;
         }
         else if(moved >= VIEW_LEFT)
         {
            this.direction = -1;
         }
         bitmap.x = Math.max(leftmost,Math.min(moved,VIEW_LEFT));
      }

      private function removeFixture() : void
      {
         this.shade.visible = false;
         if(this.fixture == null)
         {
            return;
         }
         var removed:* = this.fixture;
         this.fixture = null;
         try
         {
            removed.onLoadAttemptComplete = null;
            // Leaving the stage makes the fixture tell the game to release the image.
            if(removed.parent != null)
            {
               removed.parent.removeChild(removed);
            }
         }
         catch(failure:Error)
         {
         }
      }
   }
}

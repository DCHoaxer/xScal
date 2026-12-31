package
{
   import Shared.AS3.MenuComponent;
   import com.brokenfunction.json.decodeJson;
   import flash.display.DisplayObject;
   import flash.display.Sprite;
   import flash.events.Event;
   import flash.utils.ByteArray;
   import flash.events.FocusEvent;
   import flash.text.TextField;
   import flash.text.TextFieldType;
   import flash.utils.getDefinitionByName;
   import flash.utils.getTimer;

   // Document class of PluginSettings.swf, loaded into seventysixmenu.swf by xScal's core module. Adds the
   // main menu entry, opens the settings window from it and the xScal credits on X (keyboard or pad),
   // each as a component of the game's menu stack. One of the two is open at a time; "layer" below
   // means that one.
   public class PluginSettings extends Sprite
   {

      private static const MAIN_LIST_CHECK_FRAMES:int = 10;

      // An Esc press also reaches the game as Back within this time; that Back must not close another layer.
      private static const ESCAPE_SAME_PRESS_MS:int = 700;

      private static const CLOSE_DELAY_FRAMES:int = 2;

      private static const CLOSE_WAIT_MAX_MS:int = 1500;

      // The core module attaches xScal's call() to this object.
      public var __SFCodeObj:Object = {};

      private var window:PluginSettingsWindow;

      private var windowBackground:SeasonBackground = new SeasonBackground();

      private var credits:XScalCredits;

      // The open window or credits, null when neither is open.
      private var layer:* = null;

      private var input:KeyInput;

      // Starts true, so an X held when the menu loads does not open the credits.
      private var creditsKeyHeld:Boolean = true;

      // Children of root1 that the credits hid, shown again when they close.
      private var hiddenByLayer:Array = [];

      // The active component while the game's Back runs: Back activates the previous component in its
      // history, and this one keeps the main list out of that step.
      private var backstop:MenuComponent;

      private var mainMenu:MainMenuLink;

      private var root1:* = null;

      private var frameCount:int = 0;

      private var published:Boolean = false;

      private var activatingBackstop:Boolean = false;

      private var backPending:Boolean = false;

      private var closePending:Boolean = false;

      private var closeRequestedAt:int = 0;

      private var closeDelayFrames:int = 0;

      private var lastEscapeAt:int = -100000;

      private var hintsAdded:Array = [];

      private var acceptHint:* = null;

      private var stepHint:* = null;

      private var moveHint:* = null;

      public function PluginSettings()
      {
         super();
         this.backstop = new MenuComponent();
         this.backstop.visible = false;
         this.backstop.addEventListener(FocusEvent.FOCUS_IN,this.onBackstopFocused);
         this.addChild(this.backstop);
         this.window = new PluginSettingsWindow();
         this.window.writeEnabled = this.writeEnabled;
         this.window.readPlugins = this.readPlugins;
         this.window.writeOption = this.writeOption;
         this.window.readDescription = this.readDescription;
         this.window.onEscape = this.onEscapePressed;
         this.addChild(this.window);
         this.input = new KeyInput(this);
         this.credits = new XScalCredits();
         this.credits.onEscape = this.onEscapePressed;
         this.credits.input = this.input;
         this.credits.addEventListener(XScalCredits.FINISHED,this.onCreditsFinished);
         this.addChild(this.credits);
         this.mainMenu = new MainMenuLink(this.openWindow,this.openCredits);
         this.mainMenu.setEntryText(Texts.get("entry"));
         this.mainMenu.setCreditsHintText(Texts.get("credits_hint"));
         this.addEventListener(Event.ENTER_FRAME,this.onEnterFrame);
      }

      // Read by the core module every frame: mainmenu.swf draws the news panel under the window and
      // the credits.
      public function get isWindowOpen() : Boolean
      {
         return this.layer != null;
      }

      // Read by the core module every frame: it plays the credits music while this is true.
      public function get isCreditsOpen() : Boolean
      {
         return this.layer === this.credits;
      }

      // Set by the core module once the SWF has loaded: src/modules/core/credits.txt from the DLL.
      public function set creditsText(text:String) : void
      {
         this.credits.text = text;
      }

      // Set by the core module once the SWF has loaded.
      public function set language(code:String) : void
      {
         Texts.language = code;
         this.mainMenu.setEntryText(Texts.get("entry"));
         this.mainMenu.setCreditsHintText(Texts.get("credits_hint"));
      }

      // File name of the plugin whose settings were entered, or "". The core module plays its music.
      public function get musicPlugin() : String
      {
         return this.window.musicPlugin;
      }

      // File name of the plugin whose picture the window needs, or "". The core module reads it every
      // frame and answers with showPicture.
      public function get wantedPicture() : String
      {
         return this.window.wantedPicture;
      }

      // bytes is null when the plugin has no picture or it could not be decoded.
      public function showPicture(file:String, bytes:ByteArray) : void
      {
         this.window.addPicture(file,bytes);
      }

      // The options come from a second call, so long texts and many options do not share one result,
      // which holds at most 40 KiB.
      private function readPlugins() : Array
      {
         var plugins:Array = this.readPluginArray("Plugins.GetList");
         var optionsById:Object = {};
         for each(var source:Object in this.readPluginArray("xsGetPluginOptions",2))
         {
            optionsById[source.id] = source.options;
         }
         for each(var plugin:Object in plugins)
         {
            plugin.options = plugin.id != "" && optionsById[plugin.id] is Array ? optionsById[plugin.id] : [];
         }
         return plugins;
      }

      private function readPluginArray(... callArguments) : Array
      {
         try
         {
            var answer:* = callArguments.length > 1 ? this.__SFCodeObj.call(callArguments[0],callArguments[1]) : this.__SFCodeObj.call(callArguments[0]);
            var decoded:* = decodeJson.decode(String(answer),false);
            return decoded != null && decoded.plugins is Array ? decoded.plugins as Array : [];
         }
         catch(failure:Error)
         {
         }
         return [];
      }

      private function writeEnabled(file:String, enabled:Boolean) : Boolean
      {
         try
         {
            return this.__SFCodeObj.call("Plugins.SetEnabled",file,enabled) === true;
         }
         catch(failure:Error)
         {
         }
         return false;
      }

      private function writeOption(pluginId:String, optionId:String, value:*) : Boolean
      {
         try
         {
            return this.__SFCodeObj.call("xsSetPluginOption",pluginId,optionId,value) === true;
         }
         catch(failure:Error)
         {
         }
         return false;
      }

      private function readDescription(pluginId:String, optionId:String) : String
      {
         try
         {
            var answer:* = this.__SFCodeObj.call("Plugins.GetOptionDescription",pluginId,optionId);
            return answer is String ? answer : "";
         }
         catch(failure:Error)
         {
         }
         return "";
      }

      private function onEnterFrame(event:Event) : void
      {
         this.frameCount++;
         if(this.frameCount % MAIN_LIST_CHECK_FRAMES == 0)
         {
            if(this.root1 == null || this.root1.stage == null)
            {
               this.root1 = this.findMenuRoot();
            }
            if(this.root1 != null)
            {
               this.publishCodeOwner();
               this.mainMenu.update(this.root1);
            }
         }
         this.readCreditsKey();
         // Every frame, because the game shows the main list again when it updates its data.
         if(this.layer != null)
         {
            this.hideMenuBehindLayer();
            this.updateWindowHints();
         }
         if(this.closePending)
         {
            this.advanceClose();
         }
         else if(this.layer != null && (this.backPending || !this.layer.visible || !this.layer.Active))
         {
            this.backPending = false;
            this.onBackedOut();
         }
      }

      private function findMenuRoot() : *
      {
         var node:DisplayObject = this;
         while(node != null)
         {
            if(isMenuRoot(node))
            {
               return node;
            }
            node = node.parent;
         }
         return null;
      }

      private static function isMenuRoot(node:*) : Boolean
      {
         try
         {
            return node.MainList != null && node.changeActiveComponent is Function;
         }
         catch(readFailure:Error)
         {
         }
         return false;
      }

      // root1 is sealed. SubListAnimation is a public clip of a dynamic class, which gives the core
      // module a path to this object for attachCodeObject.
      private function publishCodeOwner() : void
      {
         if(this.published)
         {
            return;
         }
         this.published = true;
         try
         {
            this.root1.SubListAnimation["PluginSettings"] = this;
         }
         catch(failure:Error)
         {
         }
      }

      private function openWindow() : void
      {
         this.openLayer(this.window);
      }

      private function openLayer(opened:*) : void
      {
         if(this.layer != null)
         {
            return;
         }
         this.layer = opened;
         opened.visible = true;
         opened.prepareToOpen();
         try
         {
            this.activatingBackstop = true;
            this.root1.changeActiveComponent(this.backstop);
            this.activatingBackstop = false;
            this.root1.changeActiveComponent(opened);
            // The main list stays visible behind a component it does not know.
            this.root1.MainList.visible = false;
            this.hideMenuBehindLayer();
            if(opened === this.window)
            {
               // At the bottom of root1, so the game's button hints stay above it.
               this.root1.addChildAt(this.windowBackground,0);
               this.windowBackground.open();
            }
            this.showButtonHints();
         }
         catch(failure:Error)
         {
            this.activatingBackstop = false;
            this.hideLayer();
            this.root1.MainList.visible = true;
            this.root1.changeActiveComponent(this.root1.MainList);
         }
      }

      // X on the keyboard or the pad opens the credits from the main list. On PC the game gives the main
      // list no action for either: its XButton is R on the keyboard, and pad X only changes the user on
      // Xbox.
      private function readCreditsKey() : void
      {
         if(!this.input.register())
         {
            return;
         }
         // Not read while a window is open; the X that is held when it closes counts as held.
         if(this.layer != null)
         {
            this.creditsKeyHeld = true;
            return;
         }
         var down:Boolean = this.input.isKeyDown(KeyInput.KEY_X) || this.input.isPadDown(KeyInput.PAD_X);
         var pressed:Boolean = down && !this.creditsKeyHeld;
         this.creditsKeyHeld = down;
         if(!pressed)
         {
            return;
         }
         try
         {
            var focused:TextField = this.stage != null ? this.stage.focus as TextField : null;
            if(focused != null && focused.type == TextFieldType.INPUT)
            {
               return;
            }
         }
         catch(failure:Error)
         {
            return;
         }
         this.openCredits();
      }

      // From X and from a click on the hint.
      private function openCredits() : void
      {
         if(this.layer != null || this.closePending || this.root1 == null)
         {
            return;
         }
         try
         {
            if(this.root1.ActiveComponent !== this.root1.MainList || !this.root1.MainList.visible)
            {
               return;
            }
         }
         catch(failure:Error)
         {
            return;
         }
         this.playSound("UIMenuOK");
         this.openLayer(this.credits);
      }

      private function onCreditsFinished(event:Event) : void
      {
         if(this.layer === this.credits)
         {
            this.requestClose();
         }
      }

      // The credits show alone over the menu background. Runs every frame while they are open, because
      // the game shows some of these objects again on its own updates.
      private function hideMenuBehindLayer() : void
      {
         try
         {
            var own:DisplayObject = this;
            while(own != null && own.parent !== this.root1)
            {
               own = own.parent;
            }
            var hintBar:* = this.root1.ButtonHintBar_mc;
            var count:int = int(this.root1.numChildren);
            for(var i:int = 0; i < count; i++)
            {
               var child:DisplayObject = this.root1.getChildAt(i);
               if(child === own || child === hintBar || child === this.windowBackground || !child.visible)
               {
                  continue;
               }
               child.visible = false;
               this.hiddenByLayer.push(child);
            }
         }
         catch(failure:Error)
         {
         }
      }

      // Shows every object the window or the credits hid. The game's change back to the main list sets that list's
      // visibility itself.
      private function showMenuBehindLayer() : void
      {
         for each(var child:DisplayObject in this.hiddenByLayer)
         {
            child.visible = true;
         }
         this.hiddenByLayer = [];
      }

      // The game's Back made the backstop active. The window is shown again inside that call, so no
      // frame shows the game's menu; onBackedOut decides on the next frame whether it stays.
      private function onBackstopFocused(event:FocusEvent) : void
      {
         if(this.activatingBackstop || this.layer == null || this.closePending)
         {
            return;
         }
         this.layer.visible = true;
         this.backPending = true;
      }

      private function onBackedOut() : void
      {
         if(this.root1.ActiveComponent !== this.backstop)
         {
            // The game left the window by other means, for example closing the whole menu.
            this.hideLayer();
            return;
         }
         if(getTimer() - this.lastEscapeAt <= ESCAPE_SAME_PRESS_MS)
         {
            this.reactivateWindow();
            return;
         }
         if(this.layer.leaveOptions())
         {
            this.reactivateWindow();
            return;
         }
         this.requestClose();
      }

      private function reactivateWindow() : void
      {
         this.layer.visible = true;
         this.root1.changeActiveComponent(this.layer);
         this.root1.MainList.visible = false;
         this.showButtonHints();
      }

      private function onEscapePressed() : void
      {
         this.lastEscapeAt = getTimer();
         if(this.layer == null)
         {
            return;
         }
         if(!this.layer.leaveOptions())
         {
            this.requestClose();
         }
         else
         {
            this.playSound("UIMenuMultiplayerBladeClose");
         }
      }

      // Closes once the key press that asked for it is over, so the game's Back or Start of that press
      // cannot leave the main menu.
      private function requestClose() : void
      {
         if(!this.closePending)
         {
            this.closePending = true;
            this.closeRequestedAt = getTimer();
            this.closeDelayFrames = CLOSE_DELAY_FRAMES;
            this.playSound("UIMenuMultiplayerBladeClose");
         }
      }

      private function advanceClose() : void
      {
         if(this.layer != null && this.layer.isEscapeHeld && getTimer() - this.closeRequestedAt < CLOSE_WAIT_MAX_MS)
         {
            return;
         }
         if(--this.closeDelayFrames > 0)
         {
            return;
         }
         this.closePending = false;
         var active:* = this.root1.ActiveComponent;
         var closed:* = this.layer;
         this.hideLayer();
         if((closed != null && active === closed) || active === this.backstop)
         {
            try
            {
               this.root1.clearPopouts();
               this.root1.changeActiveComponent(this.root1.MainList);
               this.root1.MainList.connectButtonBar();
            }
            catch(failure:Error)
            {
            }
         }
      }

      private function hideLayer() : void
      {
         var hidden:* = this.layer;
         this.layer = null;
         this.closePending = false;
         this.backPending = false;
         this.backstop.visible = false;
         this.showMenuBehindLayer();
         if(this.windowBackground.parent != null)
         {
            this.windowBackground.close();
            this.windowBackground.parent.removeChild(this.windowBackground);
         }
         if(hidden != null)
         {
            hidden.visible = false;
            hidden.releaseEscapeListeners();
         }
      }

      // The game's own hint bar, with the game's button texts and key glyphs. The credits get only Back,
      // like the game's credits.
      private function showButtonHints() : void
      {
         try
         {
            if(this.hintsAdded.indexOf(this.layer) < 0)
            {
               var hintClass:Class = getDefinitionByName("Shared.AS3.BSButtonHintData") as Class;
               this.layer["buttonHintBarTarget_Inspectable"] = this.root1.ButtonHintBar_mc;
               this.layer["AddButtonHintData"](new hintClass("$BACK","Tab","PSN_B","Xenon_B",1,this.onBackHintClicked));
               if(this.layer === this.window)
               {
                  this.acceptHint = new hintClass("$ACCEPT","Enter","PSN_A","Xenon_A",1,this.window.acceptSelection);
                  this.stepHint = new hintClass("","LEFT,RIGHT","_DPad_LR","_DPad_LR",1,null);
                  this.moveHint = new hintClass("","UP,DOWN","_DPad_UD","_DPad_UD",1,null);
                  this.layer["AddButtonHintData"](this.acceptHint);
                  this.layer["AddButtonHintData"](this.stepHint);
                  this.layer["AddButtonHintData"](this.moveHint);
               }
               this.hintsAdded.push(this.layer);
            }
            this.updateWindowHints();
            this.layer["connectButtonBar"]();
         }
         catch(failure:Error)
         {
         }
      }

      // Every frame while the window is open. The hints redraw only when a value differs.
      private function updateWindowHints() : void
      {
         if(this.layer !== this.window || this.moveHint == null)
         {
            return;
         }
         var accept:String = this.window.acceptHint;
         if(accept != "")
         {
            this.acceptHint.ButtonText = Texts.get(accept);
         }
         this.acceptHint.ButtonVisible = accept != "";
         this.stepHint.ButtonText = Texts.get("hint_change");
         this.stepHint.ButtonVisible = this.window.canStep;
         this.moveHint.ButtonText = Texts.get("hint_select");
         this.moveHint.ButtonVisible = this.window.canMove;
      }

      private function onBackHintClicked() : void
      {
         if(this.layer != null && !this.layer.leaveOptions())
         {
            this.requestClose();
         }
      }

      private function playSound(sound:String) : void
      {
         try
         {
            var globalFunc:* = getDefinitionByName("Shared.GlobalFunc");
            globalFunc.PlayMenuSound(sound);
         }
         catch(failure:Error)
         {
         }
      }
   }
}

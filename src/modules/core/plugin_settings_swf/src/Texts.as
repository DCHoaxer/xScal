package
{
   // The game translates $ON, $OFF, $BACK and $ACCEPT itself. These strings have no game text.
   public final class Texts
   {

      private static const TABLE:Object = {
         "entry":{"en":"XSCAL PLUGINS","pl":"WTYCZKI XSCAL","de":"XSCAL-PLUGINS","fr":"PLUGINS XSCAL","it":"PLUGIN XSCAL","es":"PLUGINS DE XSCAL","ru":"ПЛАГИНЫ XSCAL","zh":"XSCAL 插件","zh2":"XSCAL 外掛"},
         "enabled":{"en":"Enabled","pl":"Włączona","de":"Aktiviert","fr":"Activé","it":"Attivo","es":"Activado","ru":"Включён","zh":"启用","zh2":"啟用"},
         "enabled_restart":{"en":"Enabled (restart the game to apply)","pl":"Włączona (uruchom grę ponownie)","de":"Aktiviert (Spiel neu starten)","fr":"Activé (redémarrez le jeu)","it":"Attivo (riavvia il gioco)","es":"Activado (reinicia el juego)","ru":"Включён (перезапустите игру)","zh":"启用（重启游戏后生效）","zh2":"啟用（重新啟動遊戲後生效）"},
         "no_author":{"en":"Unknown author","pl":"Autor nieznany","de":"Autor unbekannt","fr":"Auteur inconnu","it":"Autore sconosciuto","es":"Autor desconocido","ru":"Автор неизвестен","zh":"作者未知","zh2":"作者不明"},
         "no_description":{"en":"No description","pl":"Brak opisu","de":"Keine Beschreibung","fr":"Aucune description","it":"Nessuna descrizione","es":"Sin descripción","ru":"Нет описания","zh":"没有说明","zh2":"沒有說明"},
         "credits_hint":{"en":"XSCAL CREDITS","pl":"TWÓRCY XSCAL","de":"XSCAL-CREDITS","fr":"CRÉDITS XSCAL","it":"RICONOSCIMENTI XSCAL","es":"CRÉDITOS DE XSCAL","ru":"АВТОРЫ XSCAL","zh":"XSCAL 制作人员","zh2":"XSCAL 製作人員"},
         "hint_select":{"en":"SELECT","pl":"WYBIERZ","de":"AUSWÄHLEN","fr":"SÉLECTIONNER","it":"SELEZIONA","es":"SELECCIONAR","ru":"ВЫБОР","zh":"选择","zh2":"選擇"},
         "hint_settings":{"en":"SETTINGS","pl":"USTAWIENIA","de":"EINSTELLUNGEN","fr":"PARAMÈTRES","it":"IMPOSTAZIONI","es":"AJUSTES","ru":"НАСТРОЙКИ","zh":"设置","zh2":"設定"},
         "hint_change":{"en":"CHANGE","pl":"ZMIEŃ","de":"ÄNDERN","fr":"MODIFIER","it":"MODIFICA","es":"CAMBIAR","ru":"ИЗМЕНИТЬ","zh":"更改","zh2":"變更"},
         "hint_turn_on":{"en":"TURN ON","pl":"WŁĄCZ","de":"EINSCHALTEN","fr":"ACTIVER","it":"ATTIVA","es":"ACTIVAR","ru":"ВКЛЮЧИТЬ","zh":"开启","zh2":"開啟"},
         "hint_turn_off":{"en":"TURN OFF","pl":"WYŁĄCZ","de":"AUSSCHALTEN","fr":"DÉSACTIVER","it":"DISATTIVA","es":"DESACTIVAR","ru":"ВЫКЛЮЧИТЬ","zh":"关闭","zh2":"關閉"},
         "no_plugins":{"en":"No xScal plugins","pl":"Brak wtyczek xScal","de":"Keine xScal-Plugins","fr":"Aucun plugin xScal","it":"Nessun plugin xScal","es":"Sin plugins de xScal","ru":"Нет плагинов xScal","zh":"没有 xScal 插件","zh2":"沒有 xScal 外掛"}
      };

      public static var language:String = "en";

      public static function get(key:String) : String
      {
         var texts:Object = TABLE[key];
         return texts[language] != null ? String(texts[language]) : String(texts["en"]);
      }
   }
}

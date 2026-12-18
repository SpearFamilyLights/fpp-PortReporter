<?php

# One entry: the settings page, under Status/Control.

$menuEntries = Array(
	Array(
		'text' => 'Port Reporter',
		'type' => 'status',
		'page' => 'settings.php',
		'wrap' => 1
	)
);

# $plugin - the plugin directory/repoName
# $menu   - the menu section being drawn
foreach ($menuEntries as $entry)
{
	if ($entry['type'] != $menu)
		continue;

	printf("<li><a href='plugin.php?plugin=%s&page=%s'>%s</a></li>\n",
		$plugin, $entry['page'], $entry['text']);
}
?>

<?php
// Settings page for fpp-PortReporter.
//
// FPP's own helpers draw and save each field into
// config/plugin.fpp-PortReporter. The running plugin watches that file, so a
// change takes effect within a second and nothing needs a restart (that is
// the 0, 0 after each setting name).
$prPlugin = 'fpp-PortReporter';
?>
<div id="global" class="settings">
	<h2>Port Reporter</h2>
	<p class="text-body">
		Publishes each string port's measured current next to the colour levels
		FPP is sending to it, once per window, on FPP's MQTT connection
		(set the broker under FPP Settings, MQTT). It also publishes which
		sequence file is playing and a list of the sequence files on this box.
		It reports nothing until a board id is set.
	</p>

	<div class="container-fluid">
		<div class="row mb-3">
			<div class="col-md-3 fw-bold">Reporting</div>
			<div class="col-md-9">
				<?php PrintSettingCheckbox('Port Reporter enabled', 'Enabled', 0, 0, '1', '0', $prPlugin, '', 1); ?>
				<div class="form-text">Switching this off also clears the plugin's retained messages (config and files) from the broker, if the box is connected to it at that moment.</div>
			</div>
		</div>

		<div class="row mb-3">
			<div class="col-md-3 fw-bold">Board id</div>
			<div class="col-md-9">
				<?php PrintSettingTextSaved('BoardId', 0, 0, 48, 32, $prPlugin, ''); ?>
				<div class="form-text">
					The name the receiving program knows this box by, such as
					<code>roof-north</code>. Lower case letters, digits and single
					hyphens only. This is the only identity the plugin sends.
				</div>
			</div>
		</div>

		<div class="row mb-3">
			<div class="col-md-3 fw-bold">Topic prefix</div>
			<div class="col-md-9">
				<?php PrintSettingTextSaved('TopicPrefix', 0, 0, 64, 32, $prPlugin, 'portreporter'); ?>
				<div class="form-text">Messages go to <code>prefix/board-id/ports</code>, <code>prefix/board-id/config</code> and <code>prefix/board-id/files</code>. The default is <code>portreporter</code>. Words of lower case letters, digits and single hyphens, joined by <code>/</code>. If your broker limits what a box may publish, the prefix has to match what it allows.</div>
			</div>
		</div>

		<div class="row mb-3">
			<div class="col-md-3 fw-bold">Window (ms)</div>
			<div class="col-md-9">
				<?php PrintSettingTextSaved('WindowMs', 0, 0, 10000, 250, $prPlugin, '1000', '', '', 'number'); ?>
				<div class="form-text">One message per window. 250 to 10000.</div>
			</div>
		</div>

		<div class="row mb-3">
			<div class="col-md-3 fw-bold">Sample interval (ms)</div>
			<div class="col-md-9">
				<?php PrintSettingTextSaved('SampleMs', 0, 0, 1000, 20, $prPlugin, '50', '', '', 'number'); ?>
				<div class="form-text">
					How often the port currents are read. 20 to 1000. The plugin slows
					itself down if reads take long, so that reading never uses more
					than a quarter of the time; the <code>rd</code> field in each message
					is the time one read took.
				</div>
			</div>
		</div>
	</div>
</div>
